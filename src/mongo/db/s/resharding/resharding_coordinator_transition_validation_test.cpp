// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/s/resharding/resharding_coordinator_transition_validation.h"

#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/timestamp.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/s/resharding/resharding_util.h"
#include "mongo/db/session/logical_session_id.h"
#include "mongo/idl/idl_parser.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/str.h"
#include "mongo/util/uuid.h"

#include <algorithm>
#include <set>
#include <string>
#include <utility>
#include <vector>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kTest

namespace mongo {
namespace {

using enum CoordinatorStateEnum;

const UUID kReshardingUUID = UUID::gen();
const UUID kSourceUUID = UUID::gen();
const NamespaceString kSourceNss = NamespaceString::createNamespaceString_forTest("db.coll");
const NamespaceString kOtherNss = NamespaceString::createNamespaceString_forTest("db.other");
const NamespaceString kTempNss =
    resharding::constructTemporaryReshardingNss(kSourceNss, kSourceUUID);
const KeyPattern kOldKey{BSON("oldKey" << 1)};
const KeyPattern kNewKey{BSON("newKey" << 1)};
const BSONObj kAbortReason = BSON("code" << ErrorCodes::InternalError << "errmsg" << "test");
const Date_t kCriticalSectionExpiresAt = Date_t::fromMillisSinceEpoch(1000000);
const Date_t kQuiescePeriodEnd = Date_t::fromMillisSinceEpoch(2000000);
constexpr int64_t kTempZoneCount = 2;

const std::vector<CoordinatorStateEnum> kAllStates{
    kUnused,
    kInitializing,
    kPreparingToDonate,
    kCloning,
    kApplying,
    kBlockingWrites,
    kAborting,
    kCommitting,
    kQuiesced,
    kDone,
};

CoordinatorTransitionFacts factsFor(CoordinatorStateEnum to) {
    return {.canEnterCritical = to == kBlockingWrites,
            .expectedTempZoneCount =
                to == kPreparingToDonate ? boost::optional<int64_t>(kTempZoneCount) : boost::none,
            .criticalSectionTimeoutScheduled = to == kCommitting,
            .coordinatorDocWrittenFulfilled = to == kInitializing};
}

DonorShardContext makeDonorContext(DonorStateEnum state) {
    DonorShardContext ctx;
    ctx.setState(state);
    return ctx;
}

RecipientShardContext makeRecipientContext(RecipientStateEnum state) {
    RecipientShardContext ctx;
    ctx.setState(state);
    return ctx;
}

ReshardingCoordinatorDocument makeDoc(CoordinatorStateEnum state,
                                      std::vector<DonorShardEntry> donors,
                                      std::vector<RecipientShardEntry> recipients) {
    ReshardingCoordinatorDocument doc(state, std::move(donors), std::move(recipients));
    doc.setCommonReshardingMetadata(
        CommonReshardingMetadata(kReshardingUUID, kSourceNss, kSourceUUID, kTempNss, kNewKey));
    doc.setSourceKey(kOldKey.toBSON());
    return doc;
}

/**
 * The happy-path document for `state`. Fields are added cumulatively as the operation progresses.
 */
ReshardingCoordinatorDocument docAt(CoordinatorStateEnum state) {
    if (state == kUnused || state == kInitializing) {
        return makeDoc(state, {}, {});
    }

    const bool allDone = state == kQuiesced || state == kDone;
    const bool reachedCloning =
        state == kCloning || state == kApplying || state == kBlockingWrites || state == kCommitting;
    const bool progressed = reachedCloning || state == kAborting;

    std::vector<DonorShardEntry> donors;
    std::vector<RecipientShardEntry> recipients;
    for (int i = 0; i < 2; ++i) {
        auto donorCtx = makeDonorContext(DonorStateEnum::kUnused);
        auto recipientCtx = makeRecipientContext(RecipientStateEnum::kUnused);
        if (allDone) {
            donorCtx.setState(DonorStateEnum::kDone);
            recipientCtx.setState(RecipientStateEnum::kDone);
        } else if (progressed) {
            donorCtx.setState(DonorStateEnum::kDonatingInitialData);
            donorCtx.setMinFetchTimestamp(Timestamp(10, i + 1));
            if (state != kCloning) {
                recipientCtx.setState(state == kCommitting ? RecipientStateEnum::kStrictConsistency
                                                           : RecipientStateEnum::kApplying);
            }
        }
        donors.emplace_back(ShardId("donor" + std::to_string(i)), donorCtx);
        recipients.emplace_back(ShardId("recipient" + std::to_string(i)), recipientCtx);
    }

    auto doc = makeDoc(state, std::move(donors), std::move(recipients));
    if (progressed) {
        doc.setCloneTimestamp(Timestamp(10, 2));
        doc.setApproxBytesToCopy(1000);
        doc.setApproxDocumentsToCopy(100);
    }
    if (state == kBlockingWrites || state == kCommitting) {
        doc.setCriticalSectionExpiresAt(kCriticalSectionExpiresAt);
    }
    if (state == kAborting) {
        doc.setAbortReason(kAbortReason);
    }
    if (state == kQuiesced) {
        doc.setUserReshardingUUID(UUID::gen());
        doc.setQuiescePeriodEnd(kQuiescePeriodEnd);
    }
    return doc;
}

ReshardingCoordinatorDocument withState(const ReshardingCoordinatorDocument& doc,
                                        CoordinatorStateEnum state) {
    auto copy = doc;
    copy.setState(state);
    return copy;
}

ReshardingCoordinatorDocument aborted(const ReshardingCoordinatorDocument& doc) {
    auto copy = doc;
    copy.setState(kAborting);
    copy.setAbortReason(kAbortReason);
    return copy;
}

ReshardingCoordinatorDocument withParticipantsDone(ReshardingCoordinatorDocument doc) {
    for (auto& donor : doc.getDonorShards()) {
        donor.getMutableState().setState(DonorStateEnum::kDone);
    }
    for (auto& recipient : doc.getRecipientShards()) {
        recipient.getMutableState().setState(RecipientStateEnum::kDone);
    }
    return doc;
}

ReshardingCoordinatorDocument withDocumentsToCopy(ReshardingCoordinatorDocument doc,
                                                  const std::vector<int64_t>& values) {
    auto donors = doc.getDonorShards();
    for (size_t i = 0; i < donors.size(); ++i) {
        donors[i].setDocumentsToCopy(values[i]);
    }
    doc.setDonorShards(std::move(donors));
    return doc;
}

ReshardingCoordinatorDocument withDocumentsFinal(ReshardingCoordinatorDocument doc,
                                                 const std::vector<int64_t>& values) {
    auto donors = doc.getDonorShards();
    for (size_t i = 0; i < donors.size(); ++i) {
        donors[i].setDocumentsFinal(values[i]);
    }
    doc.setDonorShards(std::move(donors));
    auto recipients = doc.getRecipientShards();
    for (size_t i = 0; i < recipients.size(); ++i) {
        recipients[i].setDocumentsFinal(values[i]);
    }
    doc.setRecipientShards(std::move(recipients));
    return doc;
}

ReshardingCoordinatorDocument withNumDocumentsCloned(ReshardingCoordinatorDocument doc,
                                                     const std::vector<int64_t>& values) {
    auto recipients = doc.getRecipientShards();
    for (size_t i = 0; i < recipients.size(); ++i) {
        recipients[i].getMutableState().setNumDocumentsCloned(values[i]);
    }
    doc.setRecipientShards(std::move(recipients));
    return doc;
}

/**
 * The document a count write sees: verification is on, documentsToCopy is written once recipients
 * finish cloning, and documentsFinal once they are strictly consistent.
 */
ReshardingCoordinatorDocument countWriteDocAt(CoordinatorStateEnum state) {
    auto doc = withState(docAt(state == kCloning ? kApplying : kCommitting), state);
    doc.setPerformVerification(true);
    return doc;
}

ConstraintResult validate(const ReshardingCoordinatorDocument& before,
                          const ReshardingCoordinatorDocument& proposed,
                          CoordinatorTransitionFacts facts = {}) {
    return validateCoordinatorPreTransition(
        {.before = before, .proposed = proposed, .facts = facts});
}

CollectionType makeCollection(const NamespaceString& nss,
                              const UUID& uuid,
                              const KeyPattern& keyPattern) {
    return CollectionType(nss, OID::gen(), Timestamp(1, 1), Date_t::now(), uuid, keyPattern);
}

/**
 * The post-check inputs read back after the transition commits.
 */
struct PostState {
    boost::optional<ReshardingCoordinatorDocument> durable;
    CoordinatorTransitionFacts facts;
};

/**
 * Reads that satisfy every post rule for the given edge.
 */
PostState postStateFor(const ReshardingCoordinatorDocument& before,
                       const ReshardingCoordinatorDocument& proposed,
                       const CoordinatorTransitionFacts& facts = {}) {
    PostState post{.facts = facts};
    if (proposed.getState() != kDone) {
        post.durable = proposed;
    }

    const auto& metadata = proposed.getCommonReshardingMetadata();
    const auto& from = before.getState();
    const auto& to = proposed.getState();

    if (to == kPreparingToDonate) {
        post.facts.tempColl = makeCollection(metadata.getTempReshardingNss(),
                                             metadata.getReshardingUUID(),
                                             metadata.getReshardingKey());
        post.facts.tempChunksExist = true;
        post.facts.tempTagsCount = facts.expectedTempZoneCount.value_or(0);

        post.facts.originalColl = makeCollection(
            metadata.getSourceNss(), metadata.getSourceUUID(), KeyPattern(BSON("_id" << 1)));
        post.facts.originalColl->setAllowChunkOperations(false);
    }
    if (from == kCommitting || to == kCommitting) {
        post.facts.originalColl = makeCollection(
            metadata.getSourceNss(), metadata.getReshardingUUID(), metadata.getReshardingKey());
        if (to == kCommitting) {
            post.facts.originalColl->setAllowChunkOperations(false);
        }
    }
    if ((from == kInitializing || from == kAborting) && (to == kQuiesced || to == kDone)) {
        post.facts.originalColl =
            makeCollection(metadata.getSourceNss(), metadata.getSourceUUID(), kOldKey);
    }
    return post;
}

ConstraintResult validatePost(const ReshardingCoordinatorDocument& before,
                              const ReshardingCoordinatorDocument& proposed,
                              const PostState& post) {
    return validateCoordinatorPostTransition(
        {.before = before, .proposed = proposed, .durable = post.durable, .facts = post.facts});
}

ConstraintResult validatePost(const ReshardingCoordinatorDocument& before,
                              const ReshardingCoordinatorDocument& proposed,
                              const CoordinatorTransitionFacts& facts = {}) {
    return validatePost(before, proposed, postStateFor(before, proposed, facts));
}

using DocPair = std::pair<ReshardingCoordinatorDocument, ReshardingCoordinatorDocument>;

/**
 * A success exit from committing. The user UUID is part of the immutable metadata, so a quiesced
 * exit carries it from the start. Quiescing also sets the quiesce period end.
 */
DocPair successExitPair(CoordinatorStateEnum to) {
    auto before = docAt(kCommitting);
    if (to == kQuiesced) {
        before.setUserReshardingUUID(UUID::gen());
    }
    auto proposed = withState(withParticipantsDone(before), to);
    if (to == kQuiesced) {
        proposed.setQuiescePeriodEnd(kQuiescePeriodEnd);
    }
    return {before, proposed};
}

/**
 * An abort exit. Quiesced also needs the user UUID and quiesce period end.
 */
DocPair abortExitPair(CoordinatorStateEnum from, CoordinatorStateEnum to) {
    auto before = docAt(from);
    if (from != kInitializing) {
        before.setAbortReason(kAbortReason);
    }
    if (to == kQuiesced) {
        before.setUserReshardingUUID(UUID::gen());
    }
    auto proposed = withState(before, to);
    if (from == kInitializing) {
        proposed.setAbortReason(kAbortReason);
    }
    if (to == kQuiesced) {
        proposed.setQuiescePeriodEnd(kQuiescePeriodEnd);
    }
    return {before, proposed};
}

std::vector<DocPair> forwardEdges() {
    std::vector<DocPair> edges;
    edges.emplace_back(docAt(kUnused), docAt(kInitializing));
    edges.emplace_back(docAt(kInitializing), docAt(kPreparingToDonate));
    edges.emplace_back(docAt(kPreparingToDonate), docAt(kCloning));
    edges.emplace_back(docAt(kCloning), docAt(kApplying));
    edges.emplace_back(docAt(kApplying), docAt(kBlockingWrites));
    edges.emplace_back(docAt(kBlockingWrites), docAt(kCommitting));
    return edges;
}

std::vector<DocPair> validEdges() {
    auto edges = forwardEdges();

    for (auto state : {kPreparingToDonate, kCloning, kApplying, kBlockingWrites}) {
        edges.emplace_back(docAt(state), aborted(docAt(state)));
    }

    for (auto to : {kQuiesced, kDone}) {
        edges.push_back(successExitPair(to));
    }
    for (auto from : {kInitializing, kAborting}) {
        for (auto to : {kQuiesced, kDone}) {
            edges.push_back(abortExitPair(from, to));
        }
    }

    const auto quiesced = docAt(kQuiesced);
    edges.emplace_back(quiesced, withState(quiesced, kDone));

    // Aborted in initializing, so no participants were ever chosen.
    const auto quiescedWithoutParticipants = abortExitPair(kInitializing, kQuiesced).second;
    edges.emplace_back(quiescedWithoutParticipants, withState(quiescedWithoutParticipants, kDone));

    return edges;
}

/**
 * Every (from, to) pair of states that is not in validEdges(), including self-edges.
 */
std::vector<std::pair<CoordinatorStateEnum, CoordinatorStateEnum>> disallowedEdges() {
    std::set<std::pair<CoordinatorStateEnum, CoordinatorStateEnum>> allowed;
    for (const auto& [before, proposed] : validEdges()) {
        allowed.emplace(before.getState(), proposed.getState());
    }

    std::vector<std::pair<CoordinatorStateEnum, CoordinatorStateEnum>> edges;
    for (auto from : kAllStates) {
        for (auto to : kAllStates) {
            if (!allowed.contains({from, to})) {
                edges.emplace_back(from, to);
            }
        }
    }
    return edges;
}

void assertViolated(const std::vector<std::string>& expected,
                    const ConstraintResult& result,
                    ErrorCodes::Error expectedCode = ErrorCodes::ReshardingPreconditionFailure) {
    ASSERT_EQ(result.status.code(), expectedCode);
    ASSERT_EQ(result.failed, expected);
}

void assertPostViolated(const std::vector<std::string>& expected, const ConstraintResult& result) {
    assertViolated(expected, result, ErrorCodes::ReshardingPostconditionFailure);
}

bool reportsDisallowedEdge(const ConstraintResult& result) {
    return std::find(result.failed.begin(), result.failed.end(), "isAllowedEdge") !=
        result.failed.end();
}

TEST(ReshardingCoordinatorTransitionValidationTest, AcceptsEveryAllowedEdge) {
    for (const auto& [before, proposed] : validEdges()) {
        ASSERT_OK(validate(before, proposed, factsFor(proposed.getState())).status)
            << idl::serialize(before.getState()) << " -> " << idl::serialize(proposed.getState());
    }
}

TEST(ReshardingCoordinatorTransitionValidationTest, RejectsDisallowedEdges) {
    for (const auto& [from, to] : disallowedEdges()) {
        assertViolated({"isAllowedEdge"}, validate(docAt(from), docAt(to)));
    }
}

TEST(ReshardingCoordinatorTransitionValidationTest, RejectsChangedCommonMetadata) {
    const auto before = docAt(kCloning);
    auto proposed = docAt(kApplying);
    proposed.setSourceNss(kOtherNss);

    assertViolated({"metadataUnchanged"}, validate(before, proposed));
}

TEST(ReshardingCoordinatorTransitionValidationTest, RejectsChangedExistingAbortReason) {
    const auto before = aborted(docAt(kApplying));
    auto proposed = withState(before, kDone);
    proposed.setAbortReason(BSON("code" << 1 << "errmsg" << "different"));

    assertViolated({"existingAbortReasonUnchanged"}, validate(before, proposed));
}

TEST(ReshardingCoordinatorTransitionValidationTest, RejectsChangedParticipantIds) {
    const auto before = docAt(kCloning);
    auto proposed = docAt(kApplying);
    auto donors = proposed.getDonorShards();
    donors[0].setId(ShardId("other"));
    proposed.setDonorShards(std::move(donors));

    assertViolated({"participantIdsUnchanged"}, validate(before, proposed));
}

TEST(ReshardingCoordinatorTransitionValidationTest, EnteringInitForbidsShardEntries) {
    auto proposed = docAt(kInitializing);
    proposed.setDonorShards(
        {DonorShardEntry(ShardId("donor0"), makeDonorContext(DonorStateEnum::kUnused))});

    assertViolated({"noShardEntries"}, validate(docAt(kUnused), proposed));
}

TEST(ReshardingCoordinatorTransitionValidationTest, EnteringInitForbidsCloneTimestamp) {
    auto proposed = docAt(kInitializing);
    proposed.setCloneTimestamp(Timestamp(10, 1));

    assertViolated({"noCloneTimestamp"}, validate(docAt(kUnused), proposed));
}

TEST(ReshardingCoordinatorTransitionValidationTest, EnteringInitForbidsAbortReason) {
    auto proposed = docAt(kInitializing);
    proposed.setAbortReason(kAbortReason);

    assertViolated({"noAbortReason"}, validate(docAt(kUnused), proposed));
}

TEST(ReshardingCoordinatorTransitionValidationTest, EnteringPrepRequiresParticipants) {
    const auto before = docAt(kInitializing);

    auto noRecipients = docAt(kPreparingToDonate);
    noRecipients.setRecipientShards({});
    assertViolated({"hasParticipants", "participantsUnused"}, validate(before, noRecipients));

    auto duplicateIds = docAt(kPreparingToDonate);
    auto recipients = duplicateIds.getRecipientShards();
    recipients[1].setId(recipients[0].getId());
    duplicateIds.setRecipientShards(std::move(recipients));
    assertViolated({"hasParticipants"}, validate(before, duplicateIds));
}

TEST(ReshardingCoordinatorTransitionValidationTest, EnteringPrepRequiresUnusedParticipants) {
    auto proposed = docAt(kPreparingToDonate);
    auto donors = proposed.getDonorShards();
    donors[0].getMutableState().setState(DonorStateEnum::kDonatingInitialData);
    proposed.setDonorShards(std::move(donors));

    assertViolated({"participantsUnused"}, validate(docAt(kInitializing), proposed));
}

TEST(ReshardingCoordinatorTransitionValidationTest,
     EnteringPrepRequiresPresetChunksAndZonesCleared) {
    const auto before = docAt(kInitializing);

    auto withZones = docAt(kPreparingToDonate);
    withZones.setZones(std::vector<ReshardingZoneType>{
        ReshardingZoneType("zone", BSON("a" << 1), BSON("a" << 2))});
    assertViolated({"presetChunksAndZonesCleared"}, validate(before, withZones));

    auto withPresetChunks = docAt(kPreparingToDonate);
    withPresetChunks.setPresetReshardedChunks(std::vector<ReshardedChunk>{
        ReshardedChunk(ShardId("recipient0"), BSON("a" << 1), BSON("a" << 2))});
    assertViolated({"presetChunksAndZonesCleared"}, validate(before, withPresetChunks));
}

TEST(ReshardingCoordinatorTransitionValidationTest, EnteringCloneRequiresAllDonorsReported) {
    auto proposed = docAt(kCloning);
    auto donors = proposed.getDonorShards();
    donors[0].getMutableState().setState(DonorStateEnum::kPreparingToDonate);
    proposed.setDonorShards(std::move(donors));
    assertViolated({"allDonorsReportedMinFetchTimestamp"},
                   validate(docAt(kPreparingToDonate), proposed));

    auto missingTimestamp = docAt(kCloning);
    auto missingDonors = missingTimestamp.getDonorShards();
    missingDonors[0].getMutableState().setMinFetchTimestamp(boost::none);
    missingTimestamp.setDonorShards(std::move(missingDonors));
    assertViolated({"allDonorsReportedMinFetchTimestamp"},
                   validate(docAt(kPreparingToDonate), missingTimestamp));
}

TEST(ReshardingCoordinatorTransitionValidationTest, EnteringCloneRequiresHighestMinFetchTimestamp) {
    const auto before = docAt(kPreparingToDonate);

    auto wrongTimestamp = docAt(kCloning);
    wrongTimestamp.setCloneTimestamp(Timestamp(10, 1));
    assertViolated({"cloneTimestampIsHighestMinFetch"}, validate(before, wrongTimestamp));

    auto missingTimestamp = docAt(kCloning);
    missingTimestamp.setCloneTimestamp(boost::none);
    assertViolated({"cloneTimestampIsHighestMinFetch"}, validate(before, missingTimestamp));
}

TEST(ReshardingCoordinatorTransitionValidationTest, EnteringCloneRequiresRecipientsUnused) {
    auto proposed = docAt(kCloning);
    auto recipients = proposed.getRecipientShards();
    recipients[0].getMutableState().setState(RecipientStateEnum::kApplying);
    proposed.setRecipientShards(std::move(recipients));

    assertViolated({"recipientsUnused"}, validate(docAt(kPreparingToDonate), proposed));
}

TEST(ReshardingCoordinatorTransitionValidationTest, RecipientsUnusedToleratesConcurrentAbort) {
    auto proposed = docAt(kCloning);
    auto recipients = proposed.getRecipientShards();
    recipients[0].getMutableState().setState(RecipientStateEnum::kError);
    recipients[0].getMutableState().setAbortReason(kAbortReason);
    proposed.setRecipientShards(std::move(recipients));

    ASSERT_OK(validate(docAt(kPreparingToDonate), proposed).status);
}

TEST(ReshardingCoordinatorTransitionValidationTest, EnteringCloneRequiresApproxCopySize) {
    const auto before = docAt(kPreparingToDonate);

    for (auto setter : {&ReshardingCoordinatorDocument::setApproxBytesToCopy,
                        &ReshardingCoordinatorDocument::setApproxDocumentsToCopy}) {
        auto missing = docAt(kCloning);
        (missing.*setter)(boost::none);
        assertViolated({"hasApproxCopySize"}, validate(before, missing));

        auto negative = docAt(kCloning);
        (negative.*setter)(-1);
        assertViolated({"hasApproxCopySize"}, validate(before, negative));
    }
}

TEST(ReshardingCoordinatorTransitionValidationTest, EnteringApplyRequiresRecipientsApplying) {
    auto proposed = docAt(kApplying);
    auto recipients = proposed.getRecipientShards();
    recipients[0].getMutableState().setState(RecipientStateEnum::kCloning);
    proposed.setRecipientShards(std::move(recipients));

    assertViolated({"allRecipientsApplying"}, validate(docAt(kCloning), proposed));
}

TEST(ReshardingCoordinatorTransitionValidationTest, RequiresCopyProgressUnchangedAfterCloning) {
    for (const auto& [before, proposed] : validEdges()) {
        // Copy progress is first written on entering cloning.
        if (proposed.getState() <= kCloning) {
            continue;
        }
        const auto facts = factsFor(proposed.getState());

        auto changedBytes = proposed;
        changedBytes.setApproxBytesToCopy(changedBytes.getApproxBytesToCopy().value_or(0) + 1);
        assertViolated({"copyProgressUnchanged"}, validate(before, changedBytes, facts));

        auto changedTimestamp = proposed;
        changedTimestamp.setCloneTimestamp(Timestamp(10, 3));
        assertViolated({"copyProgressUnchanged"}, validate(before, changedTimestamp, facts));
    }
}

TEST(ReshardingCoordinatorTransitionValidationTest, RequiresCloneTimestampAfterCloning) {
    const std::vector<DocPair> edges{
        {docAt(kCloning), docAt(kApplying)},
        {docAt(kApplying), docAt(kBlockingWrites)},
    };
    for (auto [before, proposed] : edges) {
        before.setCloneTimestamp(boost::none);
        proposed.setCloneTimestamp(boost::none);
        assertViolated({"hasCloneTimestamp"},
                       validate(before, proposed, factsFor(proposed.getState())));
    }

    for (auto state : {kCloning, kApplying, kBlockingWrites}) {
        auto before = docAt(state);
        before.setCloneTimestamp(boost::none);
        assertViolated({"hasCloneTimestamp"}, validate(before, aborted(before)));
    }
}

TEST(ReshardingCoordinatorTransitionValidationTest, ForbidsAbortReasonOnEveryForwardEdge) {
    for (const auto& [before, proposed] : forwardEdges()) {
        auto changed = proposed;
        changed.setAbortReason(kAbortReason);
        assertViolated({"noAbortReason"}, validate(before, changed, factsFor(proposed.getState())));
    }
}

TEST(ReshardingCoordinatorTransitionValidationTest, RequiresDocumentsToCopyAllOrNone) {
    auto proposed = docAt(kApplying);
    auto donors = proposed.getDonorShards();
    donors[0].setDocumentsToCopy(5);
    proposed.setDonorShards(std::move(donors));

    assertViolated({"documentsToCopyAllOrNone"}, validate(docAt(kCloning), proposed));
}

TEST(ReshardingCoordinatorTransitionValidationTest, EnteringBlockRequiresCriticalSectionReadiness) {
    assertViolated({"canEnterCritical"},
                   validate(docAt(kApplying), docAt(kBlockingWrites), {.canEnterCritical = false}));
}

TEST(ReshardingCoordinatorTransitionValidationTest, EnteringBlockRequiresCriticalSectionExpiry) {
    auto proposed = docAt(kBlockingWrites);
    proposed.setCriticalSectionExpiresAt(boost::none);

    assertViolated({"hasCriticalSectionExpiresAt"},
                   validate(docAt(kApplying), proposed, factsFor(kBlockingWrites)));
}

TEST(ReshardingCoordinatorTransitionValidationTest, EnteringCommitRequiresStrictConsistency) {
    auto proposed = docAt(kCommitting);
    auto recipients = proposed.getRecipientShards();
    recipients[0].getMutableState().setState(RecipientStateEnum::kApplying);
    proposed.setRecipientShards(std::move(recipients));

    assertViolated({"allRecipientsStrictlyConsistent"},
                   validate(docAt(kBlockingWrites), proposed, factsFor(kCommitting)));
}

TEST(ReshardingCoordinatorTransitionValidationTest, EnteringCommitForbidsParticipantAbortReasons) {
    auto proposed = docAt(kCommitting);
    auto recipients = proposed.getRecipientShards();
    recipients[0].getMutableState().setAbortReason(kAbortReason);
    proposed.setRecipientShards(std::move(recipients));

    assertViolated({"noParticipantAbortReason"},
                   validate(docAt(kBlockingWrites), proposed, factsFor(kCommitting)));
}

TEST(ReshardingCoordinatorTransitionValidationTest, EnteringCommitRequiresCloneTimestamp) {
    auto before = docAt(kBlockingWrites);
    before.setCloneTimestamp(boost::none);
    auto proposed = docAt(kCommitting);
    proposed.setCloneTimestamp(boost::none);

    assertViolated({"hasCloneTimestamp"}, validate(before, proposed, factsFor(kCommitting)));
}

TEST(ReshardingCoordinatorTransitionValidationTest, RequiresCriticalSectionExpiryUnchanged) {
    auto proposed = docAt(kCommitting);
    proposed.setCriticalSectionExpiresAt(Date_t::fromMillisSinceEpoch(999));

    assertViolated({"criticalSectionExpiresAtUnchanged"},
                   validate(docAt(kBlockingWrites), proposed, factsFor(kCommitting)));
}

TEST(ReshardingCoordinatorTransitionValidationTest, EnteringCommitRequiresCriticalSectionTimeout) {
    auto facts = factsFor(kCommitting);
    facts.criticalSectionTimeoutScheduled = false;

    assertViolated({"criticalSectionTimeoutScheduled"},
                   validate(docAt(kBlockingWrites), docAt(kCommitting), facts));
}

TEST(ReshardingCoordinatorTransitionValidationTest, RejectsEmptyParticipantLists) {
    auto noRecipients = docAt(kCommitting);
    noRecipients.setState(kBlockingWrites);
    noRecipients.setRecipientShards({});
    assertViolated(
        {"participantIdsUnchanged", "allRecipientsStrictlyConsistent", "noParticipantAbortReason"},
        validate(noRecipients, withState(noRecipients, kCommitting), factsFor(kCommitting)));

    auto noDonors = docAt(kCommitting);
    noDonors.setState(kBlockingWrites);
    noDonors.setDonorShards({});
    assertViolated({"participantIdsUnchanged", "noParticipantAbortReason"},
                   validate(noDonors, withState(noDonors, kCommitting), factsFor(kCommitting)));
}

TEST(ReshardingCoordinatorTransitionValidationTest, LeavingQuiescedWithoutParticipantsAddsNone) {
    const auto before = abortExitPair(kInitializing, kQuiesced).second;

    auto withDonor = withState(before, kDone);
    withDonor.setDonorShards(
        {DonorShardEntry(ShardId("donor0"), makeDonorContext(DonorStateEnum::kDone))});
    assertViolated({"participantIdsUnchanged"}, validate(before, withDonor));

    auto withRecipient = withState(before, kDone);
    withRecipient.setRecipientShards({RecipientShardEntry(
        ShardId("recipient0"), makeRecipientContext(RecipientStateEnum::kDone))});
    assertViolated({"participantIdsUnchanged"}, validate(before, withRecipient));
}

TEST(ReshardingCoordinatorTransitionValidationTest, LeavingQuiescedRejectsDroppedParticipants) {
    const auto before = docAt(kQuiesced);

    auto noDonors = withState(before, kDone);
    noDonors.setDonorShards({});
    assertViolated({"participantIdsUnchanged"}, validate(before, noDonors));

    // Empty lists are only exempt for an operation aborted before choosing participants.
    auto bothEmpty = before;
    bothEmpty.setDonorShards({});
    bothEmpty.setRecipientShards({});
    assertViolated({"participantIdsUnchanged"}, validate(bothEmpty, withState(bothEmpty, kDone)));
}

TEST(ReshardingCoordinatorTransitionValidationTest, EnteringAbortRequiresAbortReason) {
    const auto before = docAt(kApplying);
    auto proposed = withState(before, kAborting);

    assertViolated({"hasAbortReason"}, validate(before, proposed));
}

TEST(ReshardingCoordinatorTransitionValidationTest, SuccessExitRequiresAllParticipantsDone) {
    const auto before = docAt(kCommitting);
    auto proposed = withState(before, kDone);

    assertViolated({"allParticipantsDone"}, validate(before, proposed));
}

TEST(ReshardingCoordinatorTransitionValidationTest, SuccessExitForbidsAbortReason) {
    const auto before = docAt(kCommitting);
    auto proposed = withState(withParticipantsDone(before), kDone);
    proposed.setAbortReason(kAbortReason);

    assertViolated({"noAbortReason"}, validate(before, proposed));
}

TEST(ReshardingCoordinatorTransitionValidationTest, AbortExitDoesNotRequireParticipantsDone) {
    // The coordinator does not wait for participants to finish aborting before exiting.
    const auto before = docAt(kAborting);
    ASSERT_OK(validate(before, withState(before, kDone)).status);
}

TEST(ReshardingCoordinatorTransitionValidationTest, InitializingAbortExitAttachesAbortReason) {
    const auto before = docAt(kInitializing);
    auto proposed = withState(before, kDone);
    proposed.setAbortReason(kAbortReason);

    ASSERT_OK(validate(before, proposed).status);
}

TEST(ReshardingCoordinatorTransitionValidationTest, InitializingAbortExitRequiresAbortReason) {
    const auto before = docAt(kInitializing);
    assertViolated({"hasAbortReason"}, validate(before, withState(before, kDone)));
}

TEST(ReshardingCoordinatorTransitionValidationTest, ExitStateMatchesUserReshardingUUID) {
    const auto committing = docAt(kCommitting);

    auto withUserUUID = committing;
    withUserUUID.setUserReshardingUUID(UUID::gen());
    assertViolated({"exitStateMatchesUserReshardingUUID"},
                   validate(withUserUUID, withState(withParticipantsDone(withUserUUID), kDone)));

    auto quiescedWithoutUserUUID = withState(withParticipantsDone(committing), kQuiesced);
    quiescedWithoutUserUUID.setQuiescePeriodEnd(kQuiescePeriodEnd);
    assertViolated({"exitStateMatchesUserReshardingUUID"},
                   validate(committing, quiescedWithoutUserUUID));

    auto quiescedWithoutPeriodEnd = withState(withParticipantsDone(withUserUUID), kQuiesced);
    assertViolated({"exitStateMatchesUserReshardingUUID"},
                   validate(withUserUUID, quiescedWithoutPeriodEnd));
}

TEST(ReshardingCoordinatorTransitionValidationTest, ParticipantRulesTolerateConcurrentAbort) {
    auto proposed = docAt(kApplying);
    auto donors = proposed.getDonorShards();
    donors[0].getMutableState().setState(DonorStateEnum::kError);
    donors[0].getMutableState().setMinFetchTimestamp(boost::none);
    donors[0].getMutableState().setAbortReason(kAbortReason);
    proposed.setDonorShards(std::move(donors));

    ASSERT_OK(validate(docAt(kCloning), proposed).status);
}

TEST(ReshardingCoordinatorTransitionValidationTest,
     CommittingDoesNotRequireDonorsInBlockingWrites) {
    const auto before = docAt(kBlockingWrites);
    auto proposed = docAt(kCommitting);
    auto donors = proposed.getDonorShards();
    for (auto& donor : donors) {
        donor.getMutableState().setState(DonorStateEnum::kDonatingInitialData);
    }
    proposed.setDonorShards(std::move(donors));

    ASSERT_OK(validate(before, proposed, factsFor(kCommitting)).status);
}

TEST(ReshardingCoordinatorTransitionValidationTest, ReportsAllViolationsTogether) {
    auto proposed = docAt(kCloning);
    proposed.setCloneTimestamp(Timestamp(10, 1));
    proposed.setApproxBytesToCopy(-1);
    proposed.setAbortReason(kAbortReason);

    assertViolated({"cloneTimestampIsHighestMinFetch", "hasApproxCopySize", "noAbortReason"},
                   validate(docAt(kPreparingToDonate), proposed));
}

TEST(ReshardingCoordinatorTransitionValidationTest, ReportsOffendingValues) {
    auto wrongTimestamp = docAt(kCloning);
    wrongTimestamp.setCloneTimestamp(Timestamp(10, 1));
    const auto wrong = validate(docAt(kPreparingToDonate), wrongTimestamp);
    ASSERT_EQ(wrong.status.code(), ErrorCodes::ReshardingPreconditionFailure);
    ASSERT_STRING_CONTAINS(wrong.status.reason(),
                           "transition from preparing-to-donate to cloning violated:");
    ASSERT_STRING_CONTAINS(wrong.status.reason(),
                           "cloneTimestamp Timestamp(10, 1) != highest minFetchTimestamp "
                           "Timestamp(10, 2)");

    auto negativeBytes = docAt(kCloning);
    negativeBytes.setApproxBytesToCopy(-1);
    const auto negative = validate(docAt(kPreparingToDonate), negativeBytes);
    ASSERT_EQ(negative.status.code(), ErrorCodes::ReshardingPreconditionFailure);
    ASSERT_STRING_CONTAINS(negative.status.reason(), "approxBytesToCopy is negative: -1");
}

TEST(ReshardingCoordinatorTransitionValidationTest, PostAcceptsEveryAllowedEdge) {
    for (const auto& [before, proposed] : validEdges()) {
        const auto facts = factsFor(proposed.getState());
        ASSERT_OK(validatePost(before, proposed, facts).status)
            << idl::serialize(before.getState()) << " -> " << idl::serialize(proposed.getState());
    }
}

TEST(ReshardingCoordinatorTransitionValidationTest, PostRejectsDisallowedEdges) {
    for (const auto& [from, to] : disallowedEdges()) {
        assertPostViolated({"isAllowedEdge"}, validatePost(docAt(from), docAt(to)));
    }
}

TEST(ReshardingCoordinatorTransitionValidationTest, PreAndPostAllowTheSameEdges) {
    for (auto from : kAllStates) {
        for (auto to : kAllStates) {
            const auto before = docAt(from);
            const auto proposed = docAt(to);
            const auto facts = factsFor(to);
            ASSERT_EQ(reportsDisallowedEdge(validate(before, proposed, facts)),
                      reportsDisallowedEdge(validatePost(before, proposed, facts)))
                << idl::serialize(from) << " -> " << idl::serialize(to);
        }
    }
}

TEST(ReshardingCoordinatorTransitionValidationTest, PostRejectsDurableDocAfterDone) {
    const auto [before, proposed] = successExitPair(kDone);
    auto post = postStateFor(before, proposed);
    post.durable = proposed;

    assertPostViolated({"durableDocState"}, validatePost(before, proposed, post));
}

TEST(ReshardingCoordinatorTransitionValidationTest, PostRejectsMissingDurableDoc) {
    const auto before = docAt(kCloning);
    const auto proposed = docAt(kApplying);
    auto post = postStateFor(before, proposed);
    post.durable = boost::none;

    assertPostViolated({"durableDocState"}, validatePost(before, proposed, post));
}

TEST(ReshardingCoordinatorTransitionValidationTest, PostRejectsDurableDivergence) {
    const auto before = docAt(kCloning);
    const auto proposed = docAt(kApplying);
    auto post = postStateFor(before, proposed);
    post.durable->setApproxBytesToCopy(proposed.getApproxBytesToCopy().value_or(0) + 1);

    assertPostViolated({"durableMatchesProposed"}, validatePost(before, proposed, post));
}

TEST(ReshardingCoordinatorTransitionValidationTest, PostRejectsTempKeyPatternMismatch) {
    const auto before = docAt(kInitializing);
    const auto proposed = docAt(kPreparingToDonate);
    const auto facts = factsFor(proposed.getState());
    auto post = postStateFor(before, proposed, facts);

    const auto& metadata = proposed.getCommonReshardingMetadata();
    post.facts.tempColl = makeCollection(metadata.getTempReshardingNss(),
                                         metadata.getReshardingUUID(),
                                         KeyPattern(BSON("other" << 1)));

    assertPostViolated({"tempCollectionCreated"}, validatePost(before, proposed, post));
}

TEST(ReshardingCoordinatorTransitionValidationTest, PostRejectsMissingTempChunks) {
    const auto before = docAt(kInitializing);
    const auto proposed = docAt(kPreparingToDonate);
    const auto facts = factsFor(proposed.getState());
    auto post = postStateFor(before, proposed, facts);
    post.facts.tempChunksExist = false;

    assertPostViolated({"tempChunksCreated"}, validatePost(before, proposed, post));
}

TEST(ReshardingCoordinatorTransitionValidationTest, PostRequiresExpectedTempZoneCount) {
    const auto before = docAt(kInitializing);
    const auto proposed = docAt(kPreparingToDonate);
    auto facts = factsFor(proposed.getState());
    auto post = postStateFor(before, proposed, facts);
    post.facts.expectedTempZoneCount = boost::none;

    assertPostViolated({"tempZonesCreated"}, validatePost(before, proposed, post));
}

TEST(ReshardingCoordinatorTransitionValidationTest, PostRejectsTempZoneCountMismatch) {
    const auto before = docAt(kInitializing);
    const auto proposed = docAt(kPreparingToDonate);
    const auto facts = factsFor(proposed.getState());
    auto post = postStateFor(before, proposed, facts);
    post.facts.tempTagsCount = kTempZoneCount + 1;

    assertPostViolated({"tempZonesCreated"}, validatePost(before, proposed, post));
}

TEST(ReshardingCoordinatorTransitionValidationTest, PostRejectsTempZonesAfterCommit) {
    const auto before = docAt(kBlockingWrites);
    const auto proposed = docAt(kCommitting);
    auto post = postStateFor(before, proposed);
    post.facts.tempTagsCount = 1;

    assertPostViolated({"tempZonesRemoved"}, validatePost(before, proposed, post));
}

TEST(ReshardingCoordinatorTransitionValidationTest, PostRejectsUnreshardedOriginalAfterCommit) {
    const auto before = docAt(kBlockingWrites);
    const auto proposed = docAt(kCommitting);
    auto post = postStateFor(before, proposed);

    const auto& metadata = proposed.getCommonReshardingMetadata();
    post.facts.originalColl = makeCollection(
        metadata.getSourceNss(), metadata.getSourceUUID(), metadata.getReshardingKey());
    post.facts.originalColl->setAllowChunkOperations(false);

    assertPostViolated({"originalCollectionReplaced"}, validatePost(before, proposed, post));
}

TEST(ReshardingCoordinatorTransitionValidationTest, PostRejectsReplacedOriginalAfterAbortExit) {
    const auto [before, proposed] = abortExitPair(kAborting, kDone);
    auto post = postStateFor(before, proposed);

    const auto& metadata = proposed.getCommonReshardingMetadata();
    post.facts.originalColl = makeCollection(
        metadata.getSourceNss(), metadata.getReshardingUUID(), metadata.getReshardingKey());

    assertPostViolated({"originalCollectionUnchanged"}, validatePost(before, proposed, post));
}

TEST(ReshardingCoordinatorTransitionValidationTest, PostRejectsChangedOriginalKeyAfterAbortExit) {
    const auto [before, proposed] = abortExitPair(kAborting, kQuiesced);
    auto post = postStateFor(before, proposed);

    const auto& metadata = proposed.getCommonReshardingMetadata();
    post.facts.originalColl = makeCollection(
        metadata.getSourceNss(), metadata.getSourceUUID(), metadata.getReshardingKey());

    assertPostViolated({"originalCollectionUnchanged"}, validatePost(before, proposed, post));
}

TEST(ReshardingCoordinatorTransitionValidationTest, PostRequiresSourceKeyAfterAbortExit) {
    auto [before, proposed] = abortExitPair(kAborting, kDone);
    before.setSourceKey(boost::none);
    proposed.setSourceKey(boost::none);

    assertPostViolated({"originalCollectionUnchanged"}, validatePost(before, proposed));
}

TEST(ReshardingCoordinatorTransitionValidationTest, PostRejectsMissingOriginalAfterAbortExit) {
    const auto [before, proposed] = abortExitPair(kInitializing, kQuiesced);
    auto post = postStateFor(before, proposed);
    post.facts.originalColl = boost::none;

    assertPostViolated({"originalCollectionUnchanged", "migrationsResumed"},
                       validatePost(before, proposed, post));
}

TEST(ReshardingCoordinatorTransitionValidationTest, PostRejectsTempCollectionAfterCommit) {
    const auto before = docAt(kBlockingWrites);
    const auto proposed = docAt(kCommitting);
    auto post = postStateFor(before, proposed);

    const auto& metadata = proposed.getCommonReshardingMetadata();
    post.facts.tempColl = makeCollection(
        metadata.getTempReshardingNss(), metadata.getReshardingUUID(), metadata.getReshardingKey());

    assertPostViolated({"tempCollectionRemoved"}, validatePost(before, proposed, post));
}

TEST(ReshardingCoordinatorTransitionValidationTest, PostRejectsTempCollectionAfterAbortExit) {
    const auto [before, proposed] = abortExitPair(kAborting, kQuiesced);
    auto post = postStateFor(before, proposed);

    const auto& metadata = proposed.getCommonReshardingMetadata();
    post.facts.tempColl = makeCollection(
        metadata.getTempReshardingNss(), metadata.getReshardingUUID(), metadata.getReshardingKey());

    assertPostViolated({"tempCollectionRemoved"}, validatePost(before, proposed, post));
}

TEST(ReshardingCoordinatorTransitionValidationTest, PostRejectsTempChunksAfterAbortExit) {
    const auto [before, proposed] = abortExitPair(kAborting, kDone);
    auto post = postStateFor(before, proposed);
    post.facts.tempChunksExist = true;

    assertPostViolated({"tempChunksRemoved"}, validatePost(before, proposed, post));
}

TEST(ReshardingCoordinatorTransitionValidationTest, PostRejectsSourceChunksAfterSuccessExit) {
    const auto [before, proposed] = successExitPair(kDone);
    auto post = postStateFor(before, proposed);
    post.facts.sourceChunksExist = true;

    assertPostViolated({"sourceChunksRemoved"}, validatePost(before, proposed, post));
}

TEST(ReshardingCoordinatorTransitionValidationTest, PostRejectsSessionAfterSuccessExit) {
    const auto [before, proposed] = successExitPair(kQuiesced);
    auto post = postStateFor(before, proposed);

    CoordinatorSession session;
    session.setLsid(LogicalSessionId(UUID::gen(), SHA256Block()));
    session.setTxnNumber(1);
    post.durable->setSession(session);

    assertPostViolated({"sessionReleased"}, validatePost(before, proposed, post));
}

TEST(ReshardingCoordinatorTransitionValidationTest, PostRejectsSessionAfterAbortExit) {
    const auto [before, proposed] = abortExitPair(kAborting, kQuiesced);
    auto post = postStateFor(before, proposed);

    CoordinatorSession session;
    session.setLsid(LogicalSessionId(UUID::gen(), SHA256Block()));
    session.setTxnNumber(1);
    post.durable->setSession(session);

    assertPostViolated({"sessionReleased"}, validatePost(before, proposed, post));
}

TEST(ReshardingCoordinatorTransitionValidationTest, ProjectionIgnoresNonTransitionWrites) {
    const auto before = docAt(kCloning);
    const auto proposed = docAt(kApplying);
    auto post = postStateFor(before, proposed);

    auto written = proposed;
    auto donors = written.getDonorShards();
    donors[0].getMutableState().setState(DonorStateEnum::kError);
    donors[0].setDocumentsToCopy(5);
    donors[0].setDocumentsFinal(7);
    written.setDonorShards(std::move(donors));
    written.setMetrics(ReshardingCoordinatorMetrics{});

    CoordinatorSession session;
    session.setLsid(LogicalSessionId(UUID::gen(), SHA256Block()));
    session.setTxnNumber(1);
    written.setSession(session);

    post.durable = written;
    ASSERT_OK(validatePost(before, proposed, post).status);
}

TEST(ReshardingCoordinatorTransitionValidationTest, LeavingQuiescedRequiresDocumentRemoved) {
    const auto before = docAt(kQuiesced);
    const auto proposed = withState(before, kDone);
    auto post = postStateFor(before, proposed);
    post.durable = proposed;

    assertPostViolated({"durableDocState"}, validatePost(before, proposed, post));
}

TEST(ReshardingCoordinatorTransitionValidationTest, PostRequiresCoordinatorDocWritten) {
    auto facts = factsFor(kInitializing);
    facts.coordinatorDocWrittenFulfilled = false;

    assertPostViolated({"coordinatorDocWrittenFulfilled"},
                       validatePost(docAt(kUnused), docAt(kInitializing), facts));
}

TEST(ReshardingCoordinatorTransitionValidationTest, PostRequiresMigrationsStopped) {
    const auto before = docAt(kInitializing);
    const auto proposed = docAt(kPreparingToDonate);
    const auto facts = factsFor(kPreparingToDonate);
    auto post = postStateFor(before, proposed, facts);
    post.facts.originalColl->setAllowChunkOperations(true);
    post.facts.originalColl->setAllowMigrations(true);

    assertPostViolated({"migrationsStopped"}, validatePost(before, proposed, post));

    const auto commitBefore = docAt(kBlockingWrites);
    const auto commitProposed = docAt(kCommitting);
    auto commitPost = postStateFor(commitBefore, commitProposed);
    commitPost.facts.originalColl->setAllowChunkOperations(true);
    commitPost.facts.originalColl->setAllowMigrations(true);

    assertPostViolated({"migrationsStopped"},
                       validatePost(commitBefore, commitProposed, commitPost));
}

TEST(ReshardingCoordinatorTransitionValidationTest, PostRequiresMigrationsResumed) {
    const auto [before, proposed] = successExitPair(kQuiesced);
    auto post = postStateFor(before, proposed);
    post.facts.originalColl->setAllowChunkOperations(false);

    assertPostViolated({"migrationsResumed"}, validatePost(before, proposed, post));

    const auto [abortBefore, abortProposed] = abortExitPair(kAborting, kDone);
    auto abortPost = postStateFor(abortBefore, abortProposed);
    abortPost.facts.originalColl->setAllowMigrations(false);

    assertPostViolated({"migrationsResumed"}, validatePost(abortBefore, abortProposed, abortPost));
}

TEST(ReshardingCoordinatorTransitionValidationTest,
     MigrationsStoppedAppliesToUnsplittableOriginal) {
    const auto before = docAt(kBlockingWrites);
    auto proposed = docAt(kCommitting);
    proposed.setProvenance(ReshardingProvenanceEnum::kUnshardCollection);
    auto post = postStateFor(before, proposed);
    post.facts.originalColl->setAllowChunkOperations(true);
    post.facts.originalColl->setAllowMigrations(true);
    post.facts.originalColl->setUnsplittable(true);

    assertPostViolated({"migrationsStopped"}, validatePost(before, proposed, post));
}

TEST(ReshardingCoordinatorTransitionValidationTest, MigrationsRulesSkipMoveCollectionProvenance) {
    const auto before = docAt(kInitializing);
    auto proposed = docAt(kPreparingToDonate);
    proposed.setProvenance(ReshardingProvenanceEnum::kMoveCollection);
    const auto facts = factsFor(kPreparingToDonate);
    auto post = postStateFor(before, proposed, facts);
    post.facts.originalColl = boost::none;

    ASSERT_OK(validatePost(before, proposed, post).status);

    const auto [exitBefore, exitProposed] = successExitPair(kQuiesced);
    auto moveExitProposed = exitProposed;
    moveExitProposed.setProvenance(ReshardingProvenanceEnum::kBalancerMoveCollection);
    auto exitPost = postStateFor(exitBefore, moveExitProposed);
    exitPost.facts.originalColl = boost::none;

    ASSERT_OK(validatePost(exitBefore, moveExitProposed, exitPost).status);
}

const std::map<ShardId, int64_t> kFetchedDocumentsToCopy{{ShardId("donor0"), 10},
                                                         {ShardId("donor1"), 20}};

TEST(ReshardingCoordinatorTransitionValidationTest, DocumentsToCopyWriteStampsEveryDonor) {
    const auto before = countWriteDocAt(kCloning);
    const auto after = withDocumentsToCopy(before, {10, 20});

    ASSERT_OK(validateCoordinatorDocumentsToCopyWrite(before, after, kFetchedDocumentsToCopy));
}

TEST(ReshardingCoordinatorTransitionValidationTest, DocumentsToCopyWriteRejectsUnstampedDonor) {
    const auto before = countWriteDocAt(kCloning);
    auto after = withDocumentsToCopy(before, {10, 20});
    auto donors = after.getDonorShards();
    donors[1].setDocumentsToCopy(boost::none);
    after.setDonorShards(std::move(donors));

    const auto status =
        validateCoordinatorDocumentsToCopyWrite(before, after, kFetchedDocumentsToCopy);
    ASSERT_EQ(status.code(), ErrorCodes::InternalError);
    ASSERT_STRING_CONTAINS(status.reason(), "donor donor1 documentsToCopy is unset");
}

TEST(ReshardingCoordinatorTransitionValidationTest,
     DocumentsToCopyWriteRejectsWrongPositiveCounts) {
    const auto before = countWriteDocAt(kCloning);
    const auto after = withDocumentsToCopy(before, {20, 10});

    const auto status =
        validateCoordinatorDocumentsToCopyWrite(before, after, kFetchedDocumentsToCopy);
    ASSERT_EQ(status.code(), ErrorCodes::InternalError);
    ASSERT_STRING_CONTAINS(status.reason(), "donor donor0 documentsToCopy 20 != fetched 10");
    ASSERT_STRING_CONTAINS(status.reason(), "donor donor1 documentsToCopy 10 != fetched 20");
}

TEST(ReshardingCoordinatorTransitionValidationTest,
     DocumentsToCopyWriteRejectsDonorMissingFromMap) {
    const auto before = countWriteDocAt(kCloning);
    const auto after = withDocumentsToCopy(before, {10, 20});

    const auto status =
        validateCoordinatorDocumentsToCopyWrite(before, after, {{ShardId("donor0"), 10}});
    ASSERT_EQ(status.code(), ErrorCodes::InternalError);
    ASSERT_STRING_CONTAINS(status.reason(),
                           "donor donor1 is missing from the fetched documentsToCopy map");
}

TEST(ReshardingCoordinatorTransitionValidationTest, DonorDocumentsFinalWriteMatchesDelta) {
    const auto before = withDocumentsToCopy(countWriteDocAt(kBlockingWrites), {10, 20});
    const auto after = withDocumentsFinal(before, {12, 25});
    const std::map<ShardId, int64_t> deltas{{ShardId("donor0"), 2}, {ShardId("donor1"), 5}};

    ASSERT_OK(validateCoordinatorDonorDocumentsFinalWrite(before, after, deltas));
}

TEST(ReshardingCoordinatorTransitionValidationTest, DonorDocumentsFinalWriteRejectsWrongFinal) {
    const auto before = withDocumentsToCopy(countWriteDocAt(kBlockingWrites), {10, 20});
    const auto after = withDocumentsFinal(before, {12, 24});
    const std::map<ShardId, int64_t> deltas{{ShardId("donor0"), 2}, {ShardId("donor1"), 5}};

    const auto status = validateCoordinatorDonorDocumentsFinalWrite(before, after, deltas);
    ASSERT_EQ(status.code(), ErrorCodes::InternalError);
    ASSERT_STRING_CONTAINS(status.reason(),
                           "donor donor1 documentsFinal 24 != documentsToCopy 20 + delta 5");
}

TEST(ReshardingCoordinatorTransitionValidationTest, DonorDocumentsFinalWriteRequiresFullDelta) {
    const auto before = withDocumentsToCopy(countWriteDocAt(kBlockingWrites), {10, 20});
    const auto after = withDocumentsFinal(before, {12, 20});
    const std::map<ShardId, int64_t> deltas{{ShardId("donor0"), 2}};

    const auto status = validateCoordinatorDonorDocumentsFinalWrite(before, after, deltas);
    ASSERT_EQ(status.code(), ErrorCodes::InternalError);
    ASSERT_STRING_CONTAINS(status.reason(), "donor donor1 is missing from the delta map");
}

TEST(ReshardingCoordinatorTransitionValidationTest, DocumentsToCopyWriteReportsEveryDonor) {
    const auto before = countWriteDocAt(kCloning);
    const auto after = withDocumentsToCopy(before, {-1, -2});

    const auto status =
        validateCoordinatorDocumentsToCopyWrite(before, after, kFetchedDocumentsToCopy);
    ASSERT_STRING_CONTAINS(status.reason(), "donor donor0 documentsToCopy is negative: -1");
    ASSERT_STRING_CONTAINS(status.reason(), "donor donor1 documentsToCopy is negative: -2");
}

TEST(ReshardingCoordinatorTransitionValidationTest, DonorDocumentsFinalWriteReportsEveryViolation) {
    const auto before = withDocumentsToCopy(countWriteDocAt(kBlockingWrites), {10, 20});
    auto after = withDocumentsFinal(withDocumentsToCopy(before, {11, 20}), {13, 24});
    const std::map<ShardId, int64_t> deltas{
        {ShardId("donor0"), 2}, {ShardId("donor1"), 5}, {ShardId("donor9"), 1}};

    const auto status = validateCoordinatorDonorDocumentsFinalWrite(before, after, deltas);
    ASSERT_STRING_CONTAINS(status.reason(), "delta map has an entry for unknown donor donor9");
    ASSERT_STRING_CONTAINS(status.reason(), "donor donor0 documentsToCopy changed from 10 to 11");
    ASSERT_STRING_CONTAINS(status.reason(),
                           "donor donor1 documentsFinal 24 != documentsToCopy 20 + delta 5");
}

TEST(ReshardingCoordinatorTransitionValidationTest,
     DocumentsFinalWriteChecksCountsWhenParticipantsChanged) {
    const auto before = withNumDocumentsCloned(countWriteDocAt(kBlockingWrites), {10, 20});
    auto swapped = before;
    auto recipients = swapped.getRecipientShards();
    std::swap(recipients[0], recipients[1]);
    swapped.setRecipientShards(std::move(recipients));
    const auto after = withDocumentsFinal(swapped, {12, 24});
    const std::map<ShardId, int64_t> deltas{{ShardId("recipient0"), 2}, {ShardId("recipient1"), 5}};

    const auto status = validateCoordinatorRecipientDocumentsFinalWrite(before, after, deltas);
    ASSERT_STRING_CONTAINS(status.reason(),
                           "recipientShards[0] changed from recipient0 to recipient1");
    ASSERT_STRING_CONTAINS(status.reason(),
                           "recipientShards[1] changed from recipient1 to recipient0");
    ASSERT_STRING_CONTAINS(
        status.reason(),
        "recipient recipient1 documentsFinal 12 != numDocumentsCloned 20 + delta 5");
    ASSERT_STRING_CONTAINS(
        status.reason(),
        "recipient recipient0 documentsFinal 24 != numDocumentsCloned 10 + delta 2");
}

TEST(ReshardingCoordinatorTransitionValidationTest, RecipientDocumentsFinalWriteMatchesDelta) {
    const auto before = withNumDocumentsCloned(countWriteDocAt(kBlockingWrites), {10, 20});
    const auto after = withDocumentsFinal(before, {12, 25});
    const std::map<ShardId, int64_t> deltas{{ShardId("recipient0"), 2}, {ShardId("recipient1"), 5}};

    ASSERT_OK(validateCoordinatorRecipientDocumentsFinalWrite(before, after, deltas));
}

TEST(ReshardingCoordinatorTransitionValidationTest, RecipientDocumentsFinalWriteRejectsWrongFinal) {
    const auto before = withNumDocumentsCloned(countWriteDocAt(kBlockingWrites), {10, 20});
    const auto after = withDocumentsFinal(before, {12, 24});
    const std::map<ShardId, int64_t> deltas{{ShardId("recipient0"), 2}, {ShardId("recipient1"), 5}};

    const auto status = validateCoordinatorRecipientDocumentsFinalWrite(before, after, deltas);
    ASSERT_EQ(status.code(), ErrorCodes::InternalError);
    ASSERT_STRING_CONTAINS(
        status.reason(),
        "recipient recipient1 documentsFinal 24 != numDocumentsCloned 20 + delta 5");
}

TEST(ReshardingCoordinatorTransitionValidationTest, CountWritesRequireVerification) {
    const auto before = withNumDocumentsCloned(countWriteDocAt(kBlockingWrites), {10, 20});
    auto after = withDocumentsFinal(before, {12, 25});
    after.setPerformVerification(OptionalBool{});
    const std::map<ShardId, int64_t> deltas{{ShardId("recipient0"), 2}, {ShardId("recipient1"), 5}};

    const auto status = validateCoordinatorRecipientDocumentsFinalWrite(before, after, deltas);
    ASSERT_STRING_CONTAINS(status.reason(), "performVerification is not set");
    ASSERT_STRING_CONTAINS(status.reason(), "performVerification changed from");
}

TEST(ReshardingCoordinatorTransitionValidationTest, CountWritesRequireCoordinatorState) {
    const auto before = countWriteDocAt(kCloning);
    const auto after = withState(withDocumentsToCopy(before, {10, 20}), kApplying);

    const auto status =
        validateCoordinatorDocumentsToCopyWrite(before, after, kFetchedDocumentsToCopy);
    ASSERT_STRING_CONTAINS(status.reason(),
                           "coordinator state is cloning -> applying, expected cloning");
}

TEST(ReshardingCoordinatorTransitionValidationTest,
     DocumentsToCopyWriteRequiresRecipientsFinishedCloning) {
    const auto before = countWriteDocAt(kCloning);
    auto after = withDocumentsToCopy(before, {10, 20});
    auto recipients = after.getRecipientShards();
    recipients[1].getMutableState().setState(RecipientStateEnum::kCloning);
    after.setRecipientShards(std::move(recipients));

    const auto status =
        validateCoordinatorDocumentsToCopyWrite(before, after, kFetchedDocumentsToCopy);
    ASSERT_STRING_CONTAINS(status.reason(),
                           "recipient recipient1 is in state cloning, expected at least applying");
}

TEST(ReshardingCoordinatorTransitionValidationTest,
     DocumentsFinalWritesRequireStrictlyConsistentRecipients) {
    const auto before = withNumDocumentsCloned(
        withDocumentsToCopy(countWriteDocAt(kBlockingWrites), {10, 20}), {10, 20});
    auto after = withDocumentsFinal(before, {12, 25});
    auto recipients = after.getRecipientShards();
    recipients[0].getMutableState().setState(RecipientStateEnum::kApplying);
    after.setRecipientShards(std::move(recipients));
    const std::string expected =
        "recipient recipient0 is in state applying, expected at least strict-consistency";

    ASSERT_STRING_CONTAINS(validateCoordinatorDonorDocumentsFinalWrite(
                               before, after, {{ShardId("donor0"), 2}, {ShardId("donor1"), 5}})
                               .reason(),
                           expected);
    ASSERT_STRING_CONTAINS(
        validateCoordinatorRecipientDocumentsFinalWrite(
            before, after, {{ShardId("recipient0"), 2}, {ShardId("recipient1"), 5}})
            .reason(),
        expected);
}

TEST(ReshardingCoordinatorTransitionValidationTest,
     CountWriteRecipientRulesTolerateConcurrentAbort) {
    const auto before = withNumDocumentsCloned(countWriteDocAt(kBlockingWrites), {10, 20});
    auto after = withDocumentsFinal(before, {12, 25});
    auto recipients = after.getRecipientShards();
    recipients[0].getMutableState().setState(RecipientStateEnum::kError);
    recipients[0].getMutableState().setAbortReason(kAbortReason);
    after.setRecipientShards(std::move(recipients));

    ASSERT_OK(validateCoordinatorRecipientDocumentsFinalWrite(
        before, after, {{ShardId("recipient0"), 2}, {ShardId("recipient1"), 5}}));
}

TEST(ReshardingCoordinatorTransitionValidationTest, MetadataRoundTripsStably) {
    auto doc = docAt(kCommitting);
    doc.setUserReshardingUUID(UUID::gen());
    doc.setStartTime(Date_t::fromMillisSinceEpoch(1234));
    doc.setPerformVerification(true);
    doc.setTelemetryContext(BSON("key" << "value"));

    // parse() returns a view onto this BSON, so keep it alive.
    const auto bson = doc.toBSON();
    const auto parsed = ReshardingCoordinatorDocument::parse(bson, IDLParserContext("test"));
    ASSERT_TRUE(doc.getCommonReshardingMetadata().toBSON().binaryEqual(
        parsed.getCommonReshardingMetadata().toBSON()));
}

}  // namespace
}  // namespace mongo
