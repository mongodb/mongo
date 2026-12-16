// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/s/resharding/resharding_coordinator_transition_validation.h"

#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/timestamp.h"
#include "mongo/db/s/resharding/resharding_transition_validation_common.h"
#include "mongo/idl/idl_parser.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/static_immortal.h"
#include "mongo/util/str.h"

#include <algorithm>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mongo {
namespace {

using enum CoordinatorStateEnum;

using CoordinatorPreConstraint = TransitionConstraint<CoordinatorPreTransitionInput>;
using CoordinatorPostConstraint = TransitionConstraint<CoordinatorPostTransitionInput>;

template <typename Entry>
Status checkIdsUnchanged(const char* field,
                         const std::vector<Entry>& before,
                         const std::vector<Entry>& proposed) {
    ViolationList violations;
    if (before.size() != proposed.size()) {
        violations.add(str::stream() << field << " size changed from " << before.size() << " to "
                                     << proposed.size());
    }
    if (proposed.empty()) {
        violations.add(str::stream() << field << " is empty");
    }
    for (size_t i = 0; i < std::min(before.size(), proposed.size()); ++i) {
        if (before[i].getId() != proposed[i].getId()) {
            violations.add(str::stream() << field << "[" << i << "] changed from "
                                         << before[i].getId() << " to " << proposed[i].getId());
        }
    }
    return violations.toStatus();
}

template <typename Entry>
Status checkNoEntries(const char* field, const std::vector<Entry>& entries) {
    if (entries.empty()) {
        return Status::OK();
    }
    return transitionViolation(str::stream()
                               << field << " has " << entries.size() << " unexpected entries");
}

template <typename Entry>
Status checkUniqueEntries(const char* field, const std::vector<Entry>& entries) {
    if (entries.empty()) {
        return transitionViolation(str::stream() << field << " is empty");
    }
    std::set<ShardId> ids;
    for (const auto& entry : entries) {
        if (!ids.insert(entry.getId()).second) {
            return transitionViolation(str::stream()
                                       << field << " has duplicate shard " << entry.getId());
        }
    }
    return Status::OK();
}

template <typename Entry, typename StateEnum>
Status checkParticipantsAtLeast(const char* role,
                                const std::vector<Entry>& entries,
                                StateEnum minimum) {
    if (entries.empty()) {
        return transitionViolation(str::stream() << role << " list is empty");
    }
    for (const auto& entry : entries) {
        const auto state = entry.getMutableState().getState();
        if (state < minimum) {
            return transitionViolation(str::stream()
                                       << role << " " << entry.getId() << " is in state "
                                       << idl::serialize(state) << ", expected at least "
                                       << idl::serialize(minimum));
        }
    }
    return Status::OK();
}

template <typename Entry, typename StateEnum>
Status checkParticipantsEqual(const char* role,
                              const std::vector<Entry>& entries,
                              StateEnum expected) {
    if (entries.empty()) {
        return transitionViolation(str::stream() << role << " list is empty");
    }
    for (const auto& entry : entries) {
        const auto state = entry.getMutableState().getState();
        if (state != expected) {
            return transitionViolation(str::stream() << role << " " << entry.getId()
                                                     << " is in state " << idl::serialize(state)
                                                     << ", expected " << idl::serialize(expected));
        }
    }
    return Status::OK();
}

template <typename Entry>
Status checkNoParticipantAbortReason(const char* role, const std::vector<Entry>& entries) {
    if (entries.empty()) {
        return transitionViolation(str::stream() << role << " list is empty");
    }
    for (const auto& entry : entries) {
        if (const auto& abortReason = entry.getMutableState().getAbortReason()) {
            return transitionViolation(str::stream() << "unexpected abort reason on " << role << " "
                                                     << entry.getId() << ": " << *abortReason);
        }
    }
    return Status::OK();
}

Status checkParticipantIdsUnchanged(const ReshardingCoordinatorDocument& before,
                                    const ReshardingCoordinatorDocument& after) {
    ViolationList violations;
    violations.add(
        checkIdsUnchanged("donorShards", before.getDonorShards(), after.getDonorShards()));
    violations.add(checkIdsUnchanged(
        "recipientShards", before.getRecipientShards(), after.getRecipientShards()));
    return violations.toStatus();
}

Status checkAllParticipantsDone(const ReshardingCoordinatorDocument& doc) {
    Status status = checkParticipantsEqual("donor", doc.getDonorShards(), DonorStateEnum::kDone);
    if (!status.isOK()) {
        return status;
    }
    return checkParticipantsEqual("recipient", doc.getRecipientShards(), RecipientStateEnum::kDone);
}

/**
 * Participant progress rules are skipped once any participant has aborted: the operation is
 * already aborting, and participant invariants belong to the participant validators.
 */
bool anyParticipantAborted(const ReshardingCoordinatorDocument& doc) {
    const auto aborted = [](const auto& entry) {
        return entry.getMutableState().getAbortReason().has_value();
    };
    return std::any_of(doc.getDonorShards().begin(), doc.getDonorShards().end(), aborted) ||
        std::any_of(doc.getRecipientShards().begin(), doc.getRecipientShards().end(), aborted);
}

/**
 * The coordinator document fields a state transition owns.
 * TODO(SERVER-139944): Validate session txnNumber ordering.
 * TODO(SERVER-139945): Validate zones.
 */
BSONObj transitionProjection(const ReshardingCoordinatorDocument& doc) {
    BSONObjBuilder builder;
    const auto appendIfSet = [&](std::string_view name, const auto& value) {
        if (value) {
            builder.append(name, *value);
        }
    };
    const auto appendIds = [&](std::string_view name, const auto& entries) {
        BSONArrayBuilder ids{builder.subarrayStart(name)};
        for (const auto& entry : entries) {
            ids.append(entry.getId().toString());
        }
    };

    builder.append("commonReshardingMetadata", doc.getCommonReshardingMetadata().toBSON());
    builder.append("state", idl::serialize(doc.getState()));
    appendIfSet("cloneTimestamp", doc.getCloneTimestamp());
    appendIfSet("approxBytesToCopy", doc.getApproxBytesToCopy());
    appendIfSet("approxDocumentsToCopy", doc.getApproxDocumentsToCopy());
    appendIfSet("abortReason", doc.getAbortReason());
    appendIfSet("criticalSectionExpiresAt", doc.getCriticalSectionExpiresAt());
    appendIfSet("quiescePeriodEnd", doc.getQuiescePeriodEnd());
    appendIds("donorIds", doc.getDonorShards());
    appendIds("recipientIds", doc.getRecipientShards());
    return builder.obj();
}

const CoordinatorPreConstraint kMetadataUnchanged{
    "metadataUnchanged", [](const CoordinatorPreTransitionInput& in) -> Status {
        const auto before = in.before.getCommonReshardingMetadata().toBSON();
        const auto proposed = in.proposed.getCommonReshardingMetadata().toBSON();
        if (before.binaryEqual(proposed)) {
            return Status::OK();
        }
        return transitionViolation(str::stream()
                                   << "metadata changed from " << before << " to " << proposed);
    }};

const CoordinatorPreConstraint kExistingAbortReasonUnchanged{
    "existingAbortReasonUnchanged", [](const CoordinatorPreTransitionInput& in) -> Status {
        return checkAbortReasonUnchanged(in.before.getAbortReason(), in.proposed.getAbortReason());
    }};

Status checkNoShardEntries(const ReshardingCoordinatorDocument& doc) {
    Status status = checkNoEntries("donorShards", doc.getDonorShards());
    if (!status.isOK()) {
        return status;
    }
    return checkNoEntries("recipientShards", doc.getRecipientShards());
}

/**
 * An operation aborted in kInitializing quiesces before any participants are chosen.
 */
bool quiescedWithoutParticipants(const ReshardingCoordinatorDocument& doc) {
    return doc.getState() == kQuiesced && doc.getAbortReason() && doc.getDonorShards().empty() &&
        doc.getRecipientShards().empty();
}

const CoordinatorPreConstraint kParticipantIdsUnchanged{
    "participantIdsUnchanged", [](const CoordinatorPreTransitionInput& in) -> Status {
        if (in.before.getState() < kPreparingToDonate) {
            return Status::OK();
        }
        if (quiescedWithoutParticipants(in.before)) {
            return checkNoShardEntries(in.proposed);
        }
        return checkParticipantIdsUnchanged(in.before, in.proposed);
    }};

const CoordinatorPreConstraint kNoShardEntries{
    "noShardEntries", [](const CoordinatorPreTransitionInput& in) -> Status {
        return checkNoShardEntries(in.proposed);
    }};

const CoordinatorPreConstraint kNoCloneTimestamp{
    "noCloneTimestamp", [](const CoordinatorPreTransitionInput& in) -> Status {
        const auto& cloneTimestamp = in.proposed.getCloneTimestamp();
        if (!cloneTimestamp) {
            return Status::OK();
        }
        return transitionViolation(str::stream()
                                   << "unexpected cloneTimestamp: " << *cloneTimestamp);
    }};

const CoordinatorPreConstraint kNoAbortReason{
    "noAbortReason", [](const CoordinatorPreTransitionInput& in) -> Status {
        return checkNoAbortReason(in.proposed.getAbortReason());
    }};

const CoordinatorPreConstraint kHasAbortReason{
    "hasAbortReason", [](const CoordinatorPreTransitionInput& in) -> Status {
        return checkHasAbortReason(in.proposed.getAbortReason());
    }};

const CoordinatorPreConstraint kHasParticipants{
    "hasParticipants", [](const CoordinatorPreTransitionInput& in) -> Status {
        Status status = checkUniqueEntries("donorShards", in.proposed.getDonorShards());
        if (!status.isOK()) {
            return status;
        }
        return checkUniqueEntries("recipientShards", in.proposed.getRecipientShards());
    }};

const CoordinatorPreConstraint kParticipantsUnused{
    "participantsUnused", [](const CoordinatorPreTransitionInput& in) -> Status {
        Status status =
            checkParticipantsEqual("donor", in.proposed.getDonorShards(), DonorStateEnum::kUnused);
        if (!status.isOK()) {
            return status;
        }
        return checkParticipantsEqual(
            "recipient", in.proposed.getRecipientShards(), RecipientStateEnum::kUnused);
    }};

const CoordinatorPreConstraint kPresetChunksAndZonesCleared{
    "presetChunksAndZonesCleared", [](const CoordinatorPreTransitionInput& in) -> Status {
        if (in.proposed.getPresetReshardedChunks()) {
            return transitionViolation("presetReshardedChunks is set");
        }
        if (in.proposed.getZones()) {
            return transitionViolation("zones is set");
        }
        return Status::OK();
    }};

const CoordinatorPreConstraint kAllDonorsReportedMinFetchTimestamp{
    "allDonorsReportedMinFetchTimestamp", [](const CoordinatorPreTransitionInput& in) -> Status {
        if (anyParticipantAborted(in.proposed)) {
            return Status::OK();
        }
        const auto& donors = in.proposed.getDonorShards();
        if (donors.empty()) {
            return transitionViolation("donorShards is empty");
        }
        Status status =
            checkParticipantsAtLeast("donor", donors, DonorStateEnum::kDonatingInitialData);
        if (!status.isOK()) {
            return status;
        }
        for (const auto& donor : donors) {
            if (!donor.getMutableState().getMinFetchTimestamp()) {
                return transitionViolation(str::stream() << "donor " << donor.getId()
                                                         << " minFetchTimestamp is unset");
            }
        }
        return Status::OK();
    }};

const CoordinatorPreConstraint kCloneTimestampIsHighestMinFetch{
    "cloneTimestampIsHighestMinFetch", [](const CoordinatorPreTransitionInput& in) -> Status {
        if (anyParticipantAborted(in.proposed)) {
            return Status::OK();
        }
        const auto& cloneTimestamp = in.proposed.getCloneTimestamp();
        if (!cloneTimestamp) {
            return transitionViolation("cloneTimestamp is unset");
        }
        // Donors without a minFetchTimestamp are reported by allDonorsReportedMinFetchTimestamp.
        boost::optional<Timestamp> highest;
        for (const auto& donor : in.proposed.getDonorShards()) {
            const auto& minFetchTimestamp = donor.getMutableState().getMinFetchTimestamp();
            if (minFetchTimestamp && (!highest || *minFetchTimestamp > *highest)) {
                highest = *minFetchTimestamp;
            }
        }
        if (!highest) {
            return transitionViolation("no donor has a minFetchTimestamp");
        }
        if (*cloneTimestamp == *highest) {
            return Status::OK();
        }
        return transitionViolation(str::stream() << "cloneTimestamp " << *cloneTimestamp
                                                 << " != highest minFetchTimestamp " << *highest);
    }};

const CoordinatorPreConstraint kHasApproxCopySize{
    "hasApproxCopySize", [](const CoordinatorPreTransitionInput& in) -> Status {
        Status status = checkNonNegative("approxBytesToCopy", in.proposed.getApproxBytesToCopy());
        if (!status.isOK()) {
            return status;
        }
        return checkNonNegative("approxDocumentsToCopy", in.proposed.getApproxDocumentsToCopy());
    }};

const CoordinatorPreConstraint kAllRecipientsApplying{
    "allRecipientsApplying", [](const CoordinatorPreTransitionInput& in) -> Status {
        if (anyParticipantAborted(in.proposed)) {
            return Status::OK();
        }
        return checkParticipantsAtLeast(
            "recipient", in.proposed.getRecipientShards(), RecipientStateEnum::kApplying);
    }};

const CoordinatorPreConstraint kRecipientsUnused{
    "recipientsUnused", [](const CoordinatorPreTransitionInput& in) -> Status {
        if (anyParticipantAborted(in.proposed)) {
            return Status::OK();
        }
        return checkParticipantsEqual(
            "recipient", in.proposed.getRecipientShards(), RecipientStateEnum::kUnused);
    }};

const CoordinatorPreConstraint kCopyProgressUnchanged{
    "copyProgressUnchanged", [](const CoordinatorPreTransitionInput& in) -> Status {
        Status status = checkUnchanged(
            "cloneTimestamp", in.before.getCloneTimestamp(), in.proposed.getCloneTimestamp());
        if (!status.isOK()) {
            return status;
        }
        status = checkUnchanged("approxBytesToCopy",
                                in.before.getApproxBytesToCopy(),
                                in.proposed.getApproxBytesToCopy());
        if (!status.isOK()) {
            return status;
        }
        return checkUnchanged("approxDocumentsToCopy",
                              in.before.getApproxDocumentsToCopy(),
                              in.proposed.getApproxDocumentsToCopy());
    }};

const CoordinatorPreConstraint kDocumentsToCopyAllOrNone{
    "documentsToCopyAllOrNone", [](const CoordinatorPreTransitionInput& in) -> Status {
        // documentsToCopy is written only when performVerification is enabled and the best-effort
        // donor fetch succeeded, so it may be absent from every donor.
        const auto& donors = in.proposed.getDonorShards();
        const auto withDocumentsToCopy =
            std::count_if(donors.begin(), donors.end(), [](const auto& donor) {
                return donor.getDocumentsToCopy().has_value();
            });
        if (withDocumentsToCopy == 0 || withDocumentsToCopy == std::ssize(donors)) {
            return Status::OK();
        }
        return transitionViolation(str::stream()
                                   << "documentsToCopy is set on " << withDocumentsToCopy << " of "
                                   << donors.size() << " donor shards");
    }};

const CoordinatorPreConstraint kCanEnterCritical{
    "canEnterCritical", [](const CoordinatorPreTransitionInput& in) -> Status {
        if (in.facts.canEnterCritical) {
            return Status::OK();
        }
        return transitionViolation("coordinator is not ready to enter the critical section");
    }};

const CoordinatorPreConstraint kHasCriticalSectionExpiresAt{
    "hasCriticalSectionExpiresAt", [](const CoordinatorPreTransitionInput& in) -> Status {
        if (in.proposed.getCriticalSectionExpiresAt()) {
            return Status::OK();
        }
        return transitionViolation("criticalSectionExpiresAt is unset");
    }};

const CoordinatorPreConstraint kCriticalSectionTimeoutScheduled{
    "criticalSectionTimeoutScheduled", [](const CoordinatorPreTransitionInput& in) -> Status {
        if (in.facts.criticalSectionTimeoutScheduled) {
            return Status::OK();
        }
        return transitionViolation("critical section timeout callback is not scheduled");
    }};

const CoordinatorPreConstraint kAllRecipientsStrictlyConsistent{
    "allRecipientsStrictlyConsistent", [](const CoordinatorPreTransitionInput& in) -> Status {
        return checkParticipantsAtLeast(
            "recipient", in.proposed.getRecipientShards(), RecipientStateEnum::kStrictConsistency);
    }};

const CoordinatorPreConstraint kNoParticipantAbortReason{
    "noParticipantAbortReason", [](const CoordinatorPreTransitionInput& in) -> Status {
        Status status = checkNoParticipantAbortReason("donor", in.proposed.getDonorShards());
        if (!status.isOK()) {
            return status;
        }
        return checkNoParticipantAbortReason("recipient", in.proposed.getRecipientShards());
    }};

const CoordinatorPreConstraint kHasCloneTimestamp{
    "hasCloneTimestamp", [](const CoordinatorPreTransitionInput& in) -> Status {
        if (in.proposed.getCloneTimestamp()) {
            return Status::OK();
        }
        return transitionViolation("cloneTimestamp is unset");
    }};

const CoordinatorPreConstraint kCriticalSectionExpiresAtUnchanged{
    "criticalSectionExpiresAtUnchanged", [](const CoordinatorPreTransitionInput& in) -> Status {
        return checkUnchanged("criticalSectionExpiresAt",
                              in.before.getCriticalSectionExpiresAt(),
                              in.proposed.getCriticalSectionExpiresAt());
    }};

const CoordinatorPreConstraint kAllParticipantsDone{
    "allParticipantsDone", [](const CoordinatorPreTransitionInput& in) -> Status {
        return checkAllParticipantsDone(in.proposed);
    }};

const CoordinatorPreConstraint kExitStateMatchesUserReshardingUUID{
    "exitStateMatchesUserReshardingUUID", [](const CoordinatorPreTransitionInput& in) -> Status {
        if (in.proposed.getState() == kQuiesced) {
            if (!in.proposed.getUserReshardingUUID()) {
                return transitionViolation("userReshardingUUID is unset");
            }
            if (!in.proposed.getQuiescePeriodEnd()) {
                return transitionViolation("quiescePeriodEnd is unset");
            }
            return Status::OK();
        }
        // Quiesced -> done keeps the user resharding UUID.
        if (in.before.getState() == kQuiesced) {
            return Status::OK();
        }
        if (const auto& userReshardingUUID = in.proposed.getUserReshardingUUID()) {
            return transitionViolation(str::stream()
                                       << "unexpected userReshardingUUID: " << *userReshardingUUID);
        }
        return Status::OK();
    }};

/**
 * Every edge requires the immutable metadata, an existing abort reason, and the participant list
 * to be unchanged.
 */
TransitionCheck<CoordinatorPreTransitionInput> preCheck(const CoordinatorPreTransitionInput& in) {
    auto check = makePreTransitionCheck(in, in.before.getState(), in.proposed.getState());
    check.require(kMetadataUnchanged)
        .require(kExistingAbortReasonUnchanged)
        .require(kParticipantIdsUnchanged);
    return check;
}

ConstraintResult validateEnteringInitializing(const CoordinatorPreTransitionInput& in) {
    return preCheck(in)
        .require(kNoShardEntries)
        .require(kNoCloneTimestamp)
        .require(kNoAbortReason)
        .result();
}

ConstraintResult validateEnteringPreparingToDonate(const CoordinatorPreTransitionInput& in) {
    return preCheck(in)
        .require(kHasParticipants)
        .require(kParticipantsUnused)
        .require(kPresetChunksAndZonesCleared)
        .require(kNoCloneTimestamp)
        .require(kNoAbortReason)
        .result();
}

ConstraintResult validateEnteringCloning(const CoordinatorPreTransitionInput& in) {
    return preCheck(in)
        .require(kAllDonorsReportedMinFetchTimestamp)
        .require(kCloneTimestampIsHighestMinFetch)
        .require(kRecipientsUnused)
        .require(kHasApproxCopySize)
        .require(kNoAbortReason)
        .result();
}

ConstraintResult validateEnteringApplying(const CoordinatorPreTransitionInput& in) {
    return preCheck(in)
        .require(kHasCloneTimestamp)
        .require(kAllRecipientsApplying)
        .require(kCopyProgressUnchanged)
        .require(kDocumentsToCopyAllOrNone)
        .require(kNoAbortReason)
        .result();
}

ConstraintResult validateEnteringBlockingWrites(const CoordinatorPreTransitionInput& in) {
    return preCheck(in)
        .require(kCanEnterCritical)
        .require(kHasCloneTimestamp)
        .require(kHasCriticalSectionExpiresAt)
        .require(kCopyProgressUnchanged)
        .require(kNoAbortReason)
        .result();
}

ConstraintResult validateEnteringCommitting(const CoordinatorPreTransitionInput& in) {
    return preCheck(in)
        .require(kAllRecipientsStrictlyConsistent)
        .require(kNoParticipantAbortReason)
        .require(kHasCloneTimestamp)
        .require(kCopyProgressUnchanged)
        .require(kCriticalSectionExpiresAtUnchanged)
        .require(kCriticalSectionTimeoutScheduled)
        .require(kNoAbortReason)
        .result();
}

ConstraintResult validateEnteringAborting(const CoordinatorPreTransitionInput& in) {
    return preCheck(in).require(kHasAbortReason).require(kCopyProgressUnchanged).result();
}

ConstraintResult validateEnteringAbortingAfterCloning(const CoordinatorPreTransitionInput& in) {
    return preCheck(in)
        .require(kHasAbortReason)
        .require(kHasCloneTimestamp)
        .require(kCopyProgressUnchanged)
        .result();
}

ConstraintResult validateSuccessExit(const CoordinatorPreTransitionInput& in) {
    return preCheck(in)
        .require(kNoAbortReason)
        .require(kAllParticipantsDone)
        .require(kCopyProgressUnchanged)
        .require(kExitStateMatchesUserReshardingUUID)
        .result();
}

ConstraintResult validateAbortExit(const CoordinatorPreTransitionInput& in) {
    return preCheck(in)
        .require(kHasAbortReason)
        .require(kCopyProgressUnchanged)
        .require(kExitStateMatchesUserReshardingUUID)
        .result();
}

ConstraintResult validateLeavingQuiesced(const CoordinatorPreTransitionInput& in) {
    return preCheck(in).require(kCopyProgressUnchanged).result();
}

// Post-transition constraints.

const CoordinatorPostConstraint kDurableDocState{
    "durableDocState", [](const CoordinatorPostTransitionInput& in) -> Status {
        const bool exists = in.durable.has_value();
        if (in.proposed.getState() == kDone) {
            if (exists) {
                return transitionViolation(
                    "coordinator document still exists after the operation is done");
            }
            return Status::OK();
        }
        if (!exists) {
            return transitionViolation("coordinator document is missing");
        }
        return Status::OK();
    }};

const CoordinatorPostConstraint kDurableMatchesProposed{
    "durableMatchesProposed", [](const CoordinatorPostTransitionInput& in) -> Status {
        if (!in.durable) {
            return Status::OK();
        }
        return checkBsonMatches(
            "durable", transitionProjection(*in.durable), transitionProjection(in.proposed));
    }};

Status checkCollectionMatches(const char* name,
                              const boost::optional<CollectionType>& coll,
                              const ReshardingCoordinatorDocument& proposed) {
    if (!coll) {
        return transitionViolation(str::stream() << name << " is missing");
    }
    ViolationList violations;
    if (coll->getUuid() != proposed.getReshardingUUID()) {
        violations.add(str::stream() << name << " has uuid " << coll->getUuid() << ", expected "
                                     << proposed.getReshardingUUID());
    }
    if (!coll->getKeyPattern().toBSON().binaryEqual(proposed.getReshardingKey().toBSON())) {
        violations.add(str::stream()
                       << name << " has key pattern " << coll->getKeyPattern().toBSON()
                       << ", expected " << proposed.getReshardingKey().toBSON());
    }
    return violations.toStatus();
}

const CoordinatorPostConstraint kTempCollectionCreated{
    "tempCollectionCreated", [](const CoordinatorPostTransitionInput& in) -> Status {
        return checkCollectionMatches("temporary collection", in.facts.tempColl, in.proposed);
    }};

const CoordinatorPostConstraint kTempChunksCreated{
    "tempChunksCreated", [](const CoordinatorPostTransitionInput& in) -> Status {
        if (!in.facts.tempChunksExist) {
            return transitionViolation("temporary chunks are missing");
        }
        return Status::OK();
    }};

const CoordinatorPostConstraint kTempZonesCreated{
    "tempZonesCreated", [](const CoordinatorPostTransitionInput& in) -> Status {
        if (!in.facts.expectedTempZoneCount) {
            return transitionViolation("expected temporary zone count is unset");
        }
        if (in.facts.tempTagsCount != *in.facts.expectedTempZoneCount) {
            return transitionViolation(str::stream() << "found " << in.facts.tempTagsCount
                                                     << " temporary zone tags, expected "
                                                     << *in.facts.expectedTempZoneCount);
        }
        return Status::OK();
    }};

const CoordinatorPostConstraint kOriginalCollectionReplaced{
    "originalCollectionReplaced", [](const CoordinatorPostTransitionInput& in) -> Status {
        return checkCollectionMatches("original collection", in.facts.originalColl, in.proposed);
    }};

const CoordinatorPostConstraint kOriginalCollectionUnchanged{
    "originalCollectionUnchanged", [](const CoordinatorPostTransitionInput& in) -> Status {
        const auto& coll = in.facts.originalColl;
        if (!coll) {
            return transitionViolation("original collection is missing");
        }
        ViolationList violations;
        if (coll->getUuid() != in.proposed.getSourceUUID()) {
            violations.add(str::stream() << "original collection has uuid " << coll->getUuid()
                                         << ", expected " << in.proposed.getSourceUUID());
        }
        const auto& sourceKey = in.proposed.getSourceKey();
        if (!sourceKey) {
            violations.add("sourceKey is unset");
        } else if (!coll->getKeyPattern().toBSON().binaryEqual(*sourceKey)) {
            violations.add(str::stream()
                           << "original collection has key pattern "
                           << coll->getKeyPattern().toBSON() << ", expected " << *sourceKey);
        }
        return violations.toStatus();
    }};

const CoordinatorPostConstraint kTempCollectionRemoved{
    "tempCollectionRemoved", [](const CoordinatorPostTransitionInput& in) -> Status {
        if (in.facts.tempColl) {
            return transitionViolation(str::stream() << "temporary collection still exists: "
                                                     << in.facts.tempColl->toBSON());
        }
        return Status::OK();
    }};

const CoordinatorPostConstraint kTempChunksRemoved{
    "tempChunksRemoved", [](const CoordinatorPostTransitionInput& in) -> Status {
        if (in.facts.tempChunksExist) {
            return transitionViolation("temporary chunks still exist");
        }
        return Status::OK();
    }};

const CoordinatorPostConstraint kTempZonesRemoved{
    "tempZonesRemoved", [](const CoordinatorPostTransitionInput& in) -> Status {
        if (in.facts.tempTagsCount != 0) {
            return transitionViolation(str::stream() << "found " << in.facts.tempTagsCount
                                                     << " temporary zone tags, expected none");
        }
        return Status::OK();
    }};

const CoordinatorPostConstraint kSourceChunksRemoved{
    "sourceChunksRemoved", [](const CoordinatorPostTransitionInput& in) -> Status {
        if (in.facts.sourceChunksExist) {
            return transitionViolation("chunks for the source collection still exist");
        }
        return Status::OK();
    }};

const CoordinatorPostConstraint kSessionReleased{
    "sessionReleased", [](const CoordinatorPostTransitionInput& in) -> Status {
        if (in.durable && in.durable->getSession()) {
            return transitionViolation("coordinator session is still set");
        }
        return Status::OK();
    }};

const CoordinatorPostConstraint kCoordinatorDocWrittenFulfilled{
    "coordinatorDocWrittenFulfilled", [](const CoordinatorPostTransitionInput& in) -> Status {
        if (in.facts.coordinatorDocWrittenFulfilled) {
            return Status::OK();
        }
        return transitionViolation("coordinator document written promise is not fulfilled");
    }};

bool isMoveCollectionProvenance(const ReshardingCoordinatorDocument& doc) {
    const auto& provenance = doc.getCommonReshardingMetadata().getProvenance();
    return provenance &&
        (*provenance == ReshardingProvenanceEnum::kMoveCollection ||
         *provenance == ReshardingProvenanceEnum::kBalancerMoveCollection);
}

/**
 * Migrations are stopped when either allowMigrations or allowChunkOperations is false.
 * moveCollection is not subject to migrations.
 */
Status checkMigrationsAllowed(const CoordinatorPostTransitionInput& in, bool expectAllowed) {
    if (isMoveCollectionProvenance(in.proposed)) {
        return Status::OK();
    }
    const auto& coll = in.facts.originalColl;
    if (!coll) {
        return transitionViolation("original collection is missing");
    }
    const bool allowed = coll->getAllowMigrations() && coll->getAllowChunkOperations();
    if (allowed == expectAllowed) {
        return Status::OK();
    }
    return transitionViolation(str::stream()
                               << "migrations are still " << (expectAllowed ? "stopped" : "allowed")
                               << ": allowMigrations=" << coll->getAllowMigrations()
                               << ", allowChunkOperations=" << coll->getAllowChunkOperations());
}

const CoordinatorPostConstraint kMigrationsStopped{
    "migrationsStopped", [](const CoordinatorPostTransitionInput& in) -> Status {
        return checkMigrationsAllowed(in, false);
    }};

const CoordinatorPostConstraint kMigrationsResumed{
    "migrationsResumed", [](const CoordinatorPostTransitionInput& in) -> Status {
        return checkMigrationsAllowed(in, true);
    }};

/**
 * Every edge requires the durable document to exist (or be gone after done) and match what the
 * transition wrote.
 */
TransitionCheck<CoordinatorPostTransitionInput> postCheck(
    const CoordinatorPostTransitionInput& in) {
    auto check = makePostTransitionCheck(in, in.before.getState(), in.proposed.getState());
    check.require(kDurableDocState).require(kDurableMatchesProposed);
    return check;
}

ConstraintResult validatePostInstalled(const CoordinatorPostTransitionInput& in) {
    return postCheck(in).result();
}

ConstraintResult validatePostInitializing(const CoordinatorPostTransitionInput& in) {
    return postCheck(in).require(kCoordinatorDocWrittenFulfilled).result();
}

ConstraintResult validatePostPreparingToDonate(const CoordinatorPostTransitionInput& in) {
    return postCheck(in)
        .require(kTempCollectionCreated)
        .require(kTempChunksCreated)
        .require(kTempZonesCreated)
        .require(kMigrationsStopped)
        .result();
}

ConstraintResult validatePostCommitting(const CoordinatorPostTransitionInput& in) {
    return postCheck(in)
        .require(kOriginalCollectionReplaced)
        .require(kTempCollectionRemoved)
        .require(kTempZonesRemoved)
        .require(kMigrationsStopped)
        .result();
}

ConstraintResult validatePostSuccessExit(const CoordinatorPostTransitionInput& in) {
    return postCheck(in)
        .require(kSourceChunksRemoved)
        .require(kSessionReleased)
        .require(kMigrationsResumed)
        .result();
}

ConstraintResult validatePostAbortExit(const CoordinatorPostTransitionInput& in) {
    return postCheck(in)
        .require(kOriginalCollectionUnchanged)
        .require(kTempCollectionRemoved)
        .require(kTempChunksRemoved)
        .require(kTempZonesRemoved)
        .require(kSessionReleased)
        .require(kMigrationsResumed)
        .result();
}

/**
 * Checks that each entry's documentsFinal is its unchanged base count plus its delta. Entries are
 * matched to `before` by shard id, so every shard is checked even if the participant list changed.
 */
template <typename Entry, typename GetBase>
Status checkDocumentsFinal(const char* role,
                           const char* baseField,
                           const std::vector<Entry>& before,
                           const std::vector<Entry>& after,
                           const std::map<ShardId, int64_t>& deltas,
                           GetBase getBase) {
    ViolationList violations;
    const auto findEntry = [](const std::vector<Entry>& entries, const ShardId& id) {
        return std::find_if(entries.begin(), entries.end(), [&](const Entry& entry) {
            return entry.getId() == id;
        });
    };

    for (const auto& [shardId, delta] : deltas) {
        if (findEntry(after, shardId) == after.end()) {
            violations.add(str::stream()
                           << "delta map has an entry for unknown " << role << " " << shardId);
        }
    }

    for (const auto& entry : after) {
        const std::string shard = str::stream() << role << " " << entry.getId();
        const boost::optional<int64_t> base = getBase(entry);
        // An entry missing from `before` is reported by the participant ids check.
        if (const auto beforeEntry = findEntry(before, entry.getId());
            beforeEntry != before.end()) {
            violations.add(
                checkUnchanged((shard + " " + baseField).c_str(), getBase(*beforeEntry), base));
        }
        if (!base) {
            violations.add(str::stream() << shard << " " << baseField << " is unset");
        }
        const auto delta = deltas.find(entry.getId());
        if (delta == deltas.end()) {
            violations.add(shard + " is missing from the delta map");
        }
        const auto& documentsFinal = entry.getDocumentsFinal();
        violations.add(checkNonNegative((shard + " documentsFinal").c_str(), documentsFinal));
        if (!base || delta == deltas.end() || !documentsFinal) {
            continue;
        }
        const int64_t expected = *base + delta->second;
        if (*documentsFinal != expected) {
            violations.add(str::stream()
                           << shard << " documentsFinal " << *documentsFinal << " != " << baseField
                           << " " << *base << " + delta " << delta->second);
        }
    }
    return violations.toStatus();
}

/**
 * Count writes happen only with verification on, in coordinator state `state`, after every
 * recipient reached `minRecipientState`. Donors are not checked: their kBlockingWrites report can
 * land after these writes, and the donor delta is fetched only once the donor has blocked writes.
 */
Status checkCountWriteContext(const ReshardingCoordinatorDocument& before,
                              const ReshardingCoordinatorDocument& after,
                              CoordinatorStateEnum state,
                              RecipientStateEnum minRecipientState) {
    ViolationList violations;
    violations.add(checkParticipantIdsUnchanged(before, after));
    const bool verifiedBefore = before.getPerformVerification();
    const bool verifiedAfter = after.getPerformVerification();
    if (!verifiedAfter) {
        violations.add("performVerification is not set");
    }
    if (verifiedBefore != verifiedAfter) {
        violations.add(str::stream() << "performVerification changed from " << verifiedBefore
                                     << " to " << verifiedAfter);
    }
    if (before.getState() != state || after.getState() != state) {
        violations.add(str::stream() << "coordinator state is " << idl::serialize(before.getState())
                                     << " -> " << idl::serialize(after.getState()) << ", expected "
                                     << idl::serialize(state));
    }
    if (!anyParticipantAborted(after)) {
        violations.add(
            checkParticipantsAtLeast("recipient", after.getRecipientShards(), minRecipientState));
    }
    return violations.toStatus();
}

Status checkDocumentsToCopy(const ReshardingCoordinatorDocument& after,
                            const std::map<ShardId, int64_t>& expected) {
    ViolationList violations;
    for (const auto& donor : after.getDonorShards()) {
        const std::string field = str::stream() << "donor " << donor.getId() << " documentsToCopy";
        const auto& documentsToCopy = donor.getDocumentsToCopy();
        violations.add(checkNonNegative(field.c_str(), documentsToCopy));
        const auto it = expected.find(donor.getId());
        if (it == expected.end()) {
            violations.add(str::stream() << "donor " << donor.getId()
                                         << " is missing from the fetched documentsToCopy map");
        } else if (documentsToCopy && *documentsToCopy != it->second) {
            violations.add(str::stream()
                           << field << " " << *documentsToCopy << " != fetched " << it->second);
        }
    }
    return violations.toStatus();
}

using CoordinatorTransitionEdge = std::pair<CoordinatorStateEnum, CoordinatorStateEnum>;
using CoordinatorPreTransitionValidator =
    ConstraintResult (*)(const CoordinatorPreTransitionInput&);
using CoordinatorPostTransitionValidator =
    ConstraintResult (*)(const CoordinatorPostTransitionInput&);

/**
 * Every allowed edge with its pre and post validators. Keeping both in one entry means the two
 * cannot drift apart.
 */
struct CoordinatorTransitionValidators {
    CoordinatorPreTransitionValidator pre;
    CoordinatorPostTransitionValidator post = &validatePostInstalled;
};

const std::map<CoordinatorTransitionEdge, CoordinatorTransitionValidators>&
coordinatorTransitionValidators() {
    static StaticImmortal validators =
        std::map<CoordinatorTransitionEdge, CoordinatorTransitionValidators>{
            // Forward edges.
            {{kUnused, kInitializing}, {&validateEnteringInitializing, &validatePostInitializing}},
            {{kInitializing, kPreparingToDonate},
             {&validateEnteringPreparingToDonate, &validatePostPreparingToDonate}},
            {{kPreparingToDonate, kCloning}, {&validateEnteringCloning}},
            {{kCloning, kApplying}, {&validateEnteringApplying}},
            {{kApplying, kBlockingWrites}, {&validateEnteringBlockingWrites}},
            {{kBlockingWrites, kCommitting},
             {&validateEnteringCommitting, &validatePostCommitting}},
            // kAborting edges.
            {{kPreparingToDonate, kAborting}, {&validateEnteringAborting}},
            {{kCloning, kAborting}, {&validateEnteringAbortingAfterCloning}},
            {{kApplying, kAborting}, {&validateEnteringAbortingAfterCloning}},
            {{kBlockingWrites, kAborting}, {&validateEnteringAbortingAfterCloning}},
            // Success exit edges.
            {{kCommitting, kQuiesced}, {&validateSuccessExit, &validatePostSuccessExit}},
            {{kCommitting, kDone}, {&validateSuccessExit, &validatePostSuccessExit}},
            // Abort exit edges.
            {{kInitializing, kQuiesced}, {&validateAbortExit, &validatePostAbortExit}},
            {{kInitializing, kDone}, {&validateAbortExit, &validatePostAbortExit}},
            {{kAborting, kQuiesced}, {&validateAbortExit, &validatePostAbortExit}},
            {{kAborting, kDone}, {&validateAbortExit, &validatePostAbortExit}},
            // kQuiesced edges.
            {{kQuiesced, kDone}, {&validateLeavingQuiesced}},
        };
    return *validators;
}

}  // namespace

ConstraintResult validateCoordinatorPreTransition(const CoordinatorPreTransitionInput& input) {
    const auto& validators = coordinatorTransitionValidators();
    const auto it = validators.find({input.before.getState(), input.proposed.getState()});
    if (it == validators.end()) {
        return notAllowedTransition(input.before.getState(), input.proposed.getState());
    }
    return it->second.pre(input);
}

ConstraintResult validateCoordinatorPostTransition(const CoordinatorPostTransitionInput& input) {
    const auto& validators = coordinatorTransitionValidators();
    const auto it = validators.find({input.before.getState(), input.proposed.getState()});
    if (it == validators.end()) {
        return notAllowedTransition(input.before.getState(),
                                    input.proposed.getState(),
                                    ErrorCodes::ReshardingPostconditionFailure);
    }
    return it->second.post(input);
}

Status validateCoordinatorDocumentsToCopyWrite(const ReshardingCoordinatorDocument& before,
                                               const ReshardingCoordinatorDocument& after,
                                               const std::map<ShardId, int64_t>& documentsToCopy) {
    ViolationList violations;
    violations.add(checkCountWriteContext(before, after, kCloning, RecipientStateEnum::kApplying));
    violations.add(checkDocumentsToCopy(after, documentsToCopy));
    return violations.toStatus().withContext("documentsToCopy write violated");
}

Status validateCoordinatorDonorDocumentsFinalWrite(const ReshardingCoordinatorDocument& before,
                                                   const ReshardingCoordinatorDocument& after,
                                                   const std::map<ShardId, int64_t>& deltas) {
    ViolationList violations;
    violations.add(checkCountWriteContext(
        before, after, kBlockingWrites, RecipientStateEnum::kStrictConsistency));
    violations.add(checkDocumentsFinal(
        "donor",
        "documentsToCopy",
        before.getDonorShards(),
        after.getDonorShards(),
        deltas,
        [](const DonorShardEntry& donor) { return donor.getDocumentsToCopy(); }));
    return violations.toStatus().withContext("donor documentsFinal write violated");
}

Status validateCoordinatorRecipientDocumentsFinalWrite(const ReshardingCoordinatorDocument& before,
                                                       const ReshardingCoordinatorDocument& after,
                                                       const std::map<ShardId, int64_t>& deltas) {
    ViolationList violations;
    violations.add(checkCountWriteContext(
        before, after, kBlockingWrites, RecipientStateEnum::kStrictConsistency));
    violations.add(
        checkDocumentsFinal("recipient",
                            "numDocumentsCloned",
                            before.getRecipientShards(),
                            after.getRecipientShards(),
                            deltas,
                            [](const RecipientShardEntry& recipient) {
                                return recipient.getMutableState().getNumDocumentsCloned();
                            }));
    return violations.toStatus().withContext("recipient documentsFinal write violated");
}

}  // namespace mongo
