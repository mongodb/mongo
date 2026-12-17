// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/oid.h"
#include "mongo/bson/simple_bsonobj_comparator.h"
#include "mongo/bson/timestamp.h"
#include "mongo/db/global_catalog/chunk.h"
#include "mongo/db/global_catalog/chunk_manager.h"
#include "mongo/db/global_catalog/chunks_test_util.h"
#include "mongo/db/global_catalog/type_chunk.h"
#include "mongo/db/keypattern.h"
#include "mongo/db/sharding_environment/shard_id.h"
#include "mongo/db/versioning_protocol/chunk_version.h"
#include "mongo/platform/random.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/time_support.h"
#include "mongo/util/uuid.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <absl/container/node_hash_map.h>
// IWYU pragma: no_include "ext/alloc_traits.h"

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kTest

namespace mongo {

using chunks_test_util::assertEqualChunkInfo;
using chunks_test_util::calculateCollVersion;
using chunks_test_util::calculateIntermediateShardKey;
using chunks_test_util::genChunkVector;
using chunks_test_util::genRandomSplitPoints;
using chunks_test_util::performRandomChunkOperations;
using chunks_test_util::toChunkInfoPtrVector;

namespace {

PseudoRandom _random{SecureRandom().nextInt64()};

const ShardId kThisShard("testShard");
const ShardId kAnotherShard("anotherTestShard");

ShardPlacementVersionMap getShardVersionMap(const ChunkMap& chunkMap) {
    return chunkMap.getShardPlacementVersionMap();
}

std::map<ShardId, ChunkVersion> calculateShardVersions(
    const std::vector<std::shared_ptr<ChunkInfo>>& chunkVector) {
    std::map<ShardId, ChunkVersion> svMap;
    for (const auto& chunk : chunkVector) {
        auto mapIt = svMap.find(chunk->getShardId());
        if (mapIt == svMap.end()) {
            svMap.emplace(chunk->getShardId(), chunk->getLastmod());
            continue;
        }
        if ((mapIt->second <=> chunk->getLastmod()) == std::partial_ordering::less) {
            mapIt->second = chunk->getLastmod();
        }
    }
    return svMap;
}

void validateChunkMap(const ChunkMap& chunkMap,
                      const std::vector<std::shared_ptr<ChunkInfo>>& chunkInfoVector,
                      bool ignorePlacementVersionChecks = false) {

    // The chunkMap should contain all the chunks
    ASSERT_EQ(chunkInfoVector.size(), chunkMap.size());

    // Check collection version
    const auto expectedShardVersions = calculateShardVersions(chunkInfoVector);
    const auto expectedCollVersion = calculateCollVersion(expectedShardVersions);
    ASSERT_EQ(expectedCollVersion, chunkMap.getVersion());

    size_t i = 0;
    chunkMap.forEach([&](const auto& chunkPtr) {
        const auto& expectedChunkPtr = chunkInfoVector[i++];
        // Check that the chunk pointer is valid
        ASSERT_NOT_EQUALS(chunkPtr.get(), nullptr);
        assertEqualChunkInfo(*expectedChunkPtr, *chunkPtr);
        return true;
    });

    // Validate all shard versions
    if (!ignorePlacementVersionChecks) {
        const auto shardVersions = getShardVersionMap(chunkMap);
        ASSERT_EQ(expectedShardVersions.size(), shardVersions.size());
        for (const auto& mapIt : shardVersions) {
            ASSERT_EQ(expectedShardVersions.at(mapIt.first), mapIt.second.placementVersion);
        }
    }

    // Check that vectors are balanced in size
    auto maxVectorSize = static_cast<size_t>(std::lround(chunkMap.getMaxChunkVectorSize() * 1.5));
    auto minVectorSize = std::min(
        chunkMap.size(), static_cast<size_t>(std::lround(chunkMap.getMaxChunkVectorSize() / 2)));

    for (const auto& [maxKeyString, chunkVectorPtr] : chunkMap.getChunkVectorMap()) {
        ASSERT_GTE(chunkVectorPtr->size(), minVectorSize);
        ASSERT_LTE(chunkVectorPtr->size(), maxVectorSize);
    }
}

class ChunkMapTest : public unittest::Test {
public:
    const KeyPattern& getShardKeyPattern() const {
        return _shardKeyPattern;
    }

    const UUID& uuid() const {
        return _uuid;
    }

    const OID& collEpoch() const {
        return _epoch;
    }

    const Timestamp& collTimestamp() const {
        return _collTimestamp;
    }

    ChunkMap makeChunkMap(const std::vector<std::shared_ptr<ChunkInfo>>& chunks) const {
        const auto chunkBucketSize =
            static_cast<size_t>(_random.nextInt64(chunks.size() * 1.2) + 1);
        LOGV2(7162701, "Creating new chunk map", "chunkBucketSize"_attr = chunkBucketSize);
        return ChunkMap{collEpoch(), collTimestamp(), chunkBucketSize}.createMerged(chunks);
    }

    std::vector<ChunkType> genRandomChunkVector(size_t maxNumChunks = 30,
                                                size_t minNumChunks = 1) const {
        return chunks_test_util::genRandomChunkVector(
            _uuid, _epoch, _collTimestamp, maxNumChunks, minNumChunks);
    }

private:
    KeyPattern _shardKeyPattern{chunks_test_util::kShardKeyPattern};
    const UUID _uuid = UUID::gen();
    const OID _epoch{OID::gen()};
    const Timestamp _collTimestamp{1, 1};
};

TEST_F(ChunkMapTest, TestAddChunk) {
    ChunkVersion version({collEpoch(), collTimestamp()}, {1, 0});

    auto chunk = std::make_shared<ChunkInfo>(
        ChunkType{uuid(),
                  ChunkRange{getShardKeyPattern().globalMin(), getShardKeyPattern().globalMax()},
                  version,
                  kThisShard});

    auto newChunkMap = makeChunkMap({chunk});

    ASSERT_EQ(newChunkMap.size(), 1);

    validateChunkMap(newChunkMap, {chunk});
}

using ChunkMapLogSizeTestParam = std::pair<size_t, size_t>;

class ChunkMapLogSizeTest : public ChunkMapTest,
                            public testing::WithParamInterface<ChunkMapLogSizeTestParam> {};

TEST_P(ChunkMapLogSizeTest, LimitsLogSize) {
    const auto [numChunks, keyBytes] = GetParam();
    std::vector<BSONObj> splitPoints{getShardKeyPattern().globalMin()};
    for (size_t i = 1; i < numChunks; ++i) {
        auto key = std::to_string(10000 + i);
        key.resize(keyBytes, 'x');
        splitPoints.push_back(BSON("a" << key));
    }
    splitPoints.push_back(getShardKeyPattern().globalMax());
    const ChunkVersion version({collEpoch(), collTimestamp()}, {1, 0});
    const auto chunkMap = ChunkMap{collEpoch(), collTimestamp(), 16}.createMerged(
        toChunkInfoPtrVector(genChunkVector(uuid(), splitPoints, version, 1)));
    const auto output = chunkMap.toString();
    ASSERT_LTE(output.size(), 10'000u);
    ASSERT_STRING_CONTAINS(output, "Chunk map is too large, omitted");
    ASSERT_STRING_CONTAINS(output, "Shard placement versions");
    ASSERT_STRING_CONTAINS(output, "Collection placement version");
}

INSTANTIATE_TEST_SUITE_P(LargeRoutingTables,
                         ChunkMapLogSizeTest,
                         testing::Values(ChunkMapLogSizeTestParam{20000, 25},
                                         ChunkMapLogSizeTestParam{25, 20000},
                                         ChunkMapLogSizeTestParam{500, 500}));

TEST_F(ChunkMapTest, ConstructChunkMapRandom) {
    auto chunkVector = toChunkInfoPtrVector(genRandomChunkVector());

    const auto chunkMap = makeChunkMap(chunkVector);

    validateChunkMap(chunkMap, chunkVector);
}

TEST_F(ChunkMapTest, ConstructChunkMapRandomAllChunksSameVersion) {
    auto chunkVector = genRandomChunkVector();
    auto commonVersion = chunkVector.front().getVersion();

    // Set same version on all chunks
    for (auto& chunk : chunkVector) {
        chunk.setVersion(commonVersion);
    }

    auto chunkInfoVector = toChunkInfoPtrVector(chunkVector);
    const auto expectedShardVersions = calculateShardVersions(chunkInfoVector);
    const auto expectedCollVersion = calculateCollVersion(expectedShardVersions);

    ASSERT_EQ(commonVersion, expectedCollVersion);

    const auto chunkMap = makeChunkMap(chunkInfoVector);
    validateChunkMap(chunkMap, chunkInfoVector);
}

/*
 * Check that constucting a ChunkMap with chunks that have mismatching timestamp fails.
 */
TEST_F(ChunkMapTest, ConstructChunkMapMismatchingTimestamp) {
    auto chunkVector = toChunkInfoPtrVector(genRandomChunkVector());

    // Set a different epoch in one of the chunks
    const Timestamp wrongTimestamp{Date_t::now()};
    ASSERT_NE(wrongTimestamp, collTimestamp());
    const auto wrongChunkIdx = _random.nextInt32(chunkVector.size());
    const auto oldChunk = chunkVector.at(wrongChunkIdx);
    const auto oldVersion = oldChunk->getLastmod();
    const ChunkVersion wrongVersion{{collEpoch(), wrongTimestamp},
                                    {oldVersion.majorVersion(), oldVersion.minorVersion()}};
    chunkVector[wrongChunkIdx] = std::make_shared<ChunkInfo>(
        ChunkType{uuid(), oldChunk->getRange(), wrongVersion, oldChunk->getShardId()});

    ASSERT_THROWS_CODE(
        makeChunkMap(chunkVector), AssertionException, ErrorCodes::ChunkMetadataInconsistency);
}

TEST_F(ChunkMapTest, UpdateMapNotLeaveSmallVectors) {
    const ChunkVersion initialVersion{{collEpoch(), collTimestamp()}, {1, 0}};
    auto chunkVector = toChunkInfoPtrVector(
        genChunkVector(uuid(), genRandomSplitPoints(8), initialVersion, /*numShards=*/1));

    const auto chunkBucketSize = 4;
    LOGV2(7162703, "Constructing new chunk map", "chunkBucketSize"_attr = chunkBucketSize);
    const auto initialChunkMap =
        ChunkMap(collEpoch(), collTimestamp(), chunkBucketSize).createMerged(chunkVector);

    // Check that it contains all the chunks
    ASSERT_EQ(chunkVector.size(), initialChunkMap.size());

    auto mergedVersion = initialChunkMap.getVersion();
    mergedVersion.incMinor();

    auto mergedChunk = std::make_shared<ChunkInfo>(ChunkType{
        uuid(),
        ChunkRange{chunkVector[4]->getRange().getMin(), chunkVector.back()->getRange().getMax()},
        mergedVersion,
        kThisShard});
    const auto chunkMap = initialChunkMap.createMerged({mergedChunk});

    // Check that vectors are balanced in size
    auto maxVectorSize = std::lround(chunkMap.getMaxChunkVectorSize() * 1.5);
    auto minVectorSize = std::min(
        chunkMap.size(), static_cast<size_t>(std::lround(chunkMap.getMaxChunkVectorSize() / 2)));

    for (const auto& [maxKeyString, chunkVectorPtr] : chunkMap.getChunkVectorMap()) {
        ASSERT_GTE(chunkVectorPtr->size(), minVectorSize);
        ASSERT_LTE(chunkVectorPtr->size(), maxVectorSize);
    }

    // Check original map is sitll valid
    validateChunkMap(initialChunkMap, chunkVector);
}


/*
 * Check that updating a ChunkMap with chunks that have mismatching timestamp fails.
 */
TEST_F(ChunkMapTest, UpdateChunkMapMismatchingTimestamp) {
    auto chunkVector = toChunkInfoPtrVector(genRandomChunkVector());

    auto chunkMap = makeChunkMap(chunkVector);
    auto collVersion = chunkMap.getVersion();

    // Set a different epoch in one of the chunks
    const Timestamp wrongTimestamp{Date_t::now()};
    const auto wrongChunkIdx = _random.nextInt32(chunkVector.size());
    const auto oldChunk = chunkVector.at(wrongChunkIdx);
    const ChunkVersion wrongVersion{{collEpoch(), wrongTimestamp},
                                    {collVersion.majorVersion(), collVersion.minorVersion()}};
    auto updateChunk = std::make_shared<ChunkInfo>(
        ChunkType{uuid(), oldChunk->getRange(), wrongVersion, oldChunk->getShardId()});

    ASSERT_THROWS_CODE(chunkMap.createMerged({updateChunk}),
                       AssertionException,
                       ErrorCodes::ChunkMetadataInconsistency);
}

/*
 * Check that updating a ChunkMap with chunks that have lower version fails.
 */
TEST_F(ChunkMapTest, UpdateChunkMapLowerVersion) {
    auto chunkVector = toChunkInfoPtrVector(genRandomChunkVector());

    auto chunkMap = makeChunkMap(chunkVector);

    const auto wrongChunkIdx = _random.nextInt32(chunkVector.size());
    const auto oldChunk = chunkVector.at(wrongChunkIdx);
    const ChunkVersion wrongVersion{{collEpoch(), collTimestamp()}, {0, 1}};
    auto updateChunk = std::make_shared<ChunkInfo>(
        ChunkType{uuid(), oldChunk->getRange(), wrongVersion, oldChunk->getShardId()});

    ASSERT_THROWS_CODE(chunkMap.createMerged({updateChunk}), AssertionException, 626840);
}

/*
 * Re-applying a chunk whose version equals the current collection version is accepted (it is not
 * rejected like a strictly-lower version) and leaves the map unchanged.
 */
TEST_F(ChunkMapTest, UpdateChunkMapSameVersion) {
    auto chunkVector = toChunkInfoPtrVector(genRandomChunkVector());

    auto chunkMap = makeChunkMap(chunkVector);
    const auto collVersion = chunkMap.getVersion();

    // Pick the chunk that carries the collection version and re-apply it verbatim.
    const auto sameVersionChunkIt =
        std::find_if(chunkVector.begin(), chunkVector.end(), [&](const auto& chunkPtr) {
            return chunkPtr->getLastmod() == collVersion;
        });
    ASSERT(sameVersionChunkIt != chunkVector.end());

    auto updatedChunkMap = chunkMap.createMerged({*sameVersionChunkIt});

    ASSERT_EQ(updatedChunkMap.getVersion(), collVersion);
    validateChunkMap(updatedChunkMap, chunkVector);

    // The original map is still valid and usable.
    validateChunkMap(chunkMap, chunkVector);
}

/*
 * Test update of ChunkMap with random chunk manipulation (splits/merges/moves);
 */
TEST_F(ChunkMapTest, UpdateChunkMapRandom) {
    auto initialChunks = genRandomChunkVector();
    auto initialChunksInfo = toChunkInfoPtrVector(initialChunks);

    const auto initialChunkMap = makeChunkMap(initialChunksInfo);

    const auto initialShardVersions = calculateShardVersions(initialChunksInfo);
    const auto initialCollVersion = calculateCollVersion(initialShardVersions);

    auto chunks = initialChunks;

    const auto maxNumChunkOps = 2 * initialChunks.size();
    const auto numChunkOps = _random.nextInt32(maxNumChunkOps);
    performRandomChunkOperations(&chunks, numChunkOps);

    auto chunksInfo = toChunkInfoPtrVector(initialChunks);

    std::vector<std::shared_ptr<ChunkInfo>> updatedChunksInfo;
    for (auto& chunkPtr : chunksInfo) {
        if ((chunkPtr->getLastmod() <=> initialCollVersion) == std::partial_ordering::greater) {
            updatedChunksInfo.push_back(std::make_shared<ChunkInfo>(ChunkType{
                uuid(), chunkPtr->getRange(), chunkPtr->getLastmod(), chunkPtr->getShardId()}));
        }
    }

    // Create updated chunk map and validate it
    auto chunkMap = initialChunkMap.createMerged(updatedChunksInfo);
    validateChunkMap(chunkMap, chunksInfo);

    // Check that the initialChunkMap is still valid and usable
    validateChunkMap(initialChunkMap, initialChunksInfo);
}

TEST_F(ChunkMapTest, TestEnumerateAllChunks) {
    ChunkVersion version{{collEpoch(), collTimestamp()}, {1, 0}};

    auto newChunkMap = makeChunkMap(
        {std::make_shared<ChunkInfo>(
             ChunkType{uuid(),
                       ChunkRange{getShardKeyPattern().globalMin(), BSON("a" << 0)},
                       version,
                       kThisShard}),

         std::make_shared<ChunkInfo>(
             ChunkType{uuid(), ChunkRange{BSON("a" << 0), BSON("a" << 100)}, version, kThisShard}),

         std::make_shared<ChunkInfo>(
             ChunkType{uuid(),
                       ChunkRange{BSON("a" << 100), getShardKeyPattern().globalMax()},
                       version,
                       kThisShard})});

    int count = 0;
    auto lastMax = getShardKeyPattern().globalMin();

    newChunkMap.forEach([&](const auto& chunkInfo) {
        ASSERT(SimpleBSONObjComparator::kInstance.evaluate(chunkInfo->getMax() > lastMax));
        lastMax = chunkInfo->getMax();
        count++;

        return true;
    });

    ASSERT_EQ(count, newChunkMap.size());
}


TEST_F(ChunkMapTest, TestIntersectingChunk) {
    ChunkVersion version{{collEpoch(), collTimestamp()}, {1, 0}};

    auto newChunkMap = makeChunkMap(
        {std::make_shared<ChunkInfo>(
             ChunkType{uuid(),
                       ChunkRange{getShardKeyPattern().globalMin(), BSON("a" << 0)},
                       version,
                       kThisShard}),

         std::make_shared<ChunkInfo>(
             ChunkType{uuid(), ChunkRange{BSON("a" << 0), BSON("a" << 100)}, version, kThisShard}),

         std::make_shared<ChunkInfo>(
             ChunkType{uuid(),
                       ChunkRange{BSON("a" << 100), getShardKeyPattern().globalMax()},
                       version,
                       kThisShard})});

    auto intersectingChunk = newChunkMap.findIntersectingChunk(BSON("a" << 50));

    ASSERT(intersectingChunk);
    ASSERT(
        SimpleBSONObjComparator::kInstance.evaluate(intersectingChunk->getMin() == BSON("a" << 0)));
    ASSERT(SimpleBSONObjComparator::kInstance.evaluate(intersectingChunk->getMax() ==
                                                       BSON("a" << 100)));

    // findIntersectingChunks returns last chunk if invoked with MaxKey
    intersectingChunk =
        newChunkMap.findIntersectingChunk(BSON("a" << getShardKeyPattern().globalMax()));
    ASSERT(SimpleBSONObjComparator::kInstance.evaluate(intersectingChunk->getMin() ==
                                                       BSON("a" << 100)));
    ASSERT(SimpleBSONObjComparator::kInstance.evaluate(intersectingChunk->getMax() ==
                                                       getShardKeyPattern().globalMax()));
}

TEST_F(ChunkMapTest, TestIntersectingChunkRandom) {
    auto chunks = toChunkInfoPtrVector(genRandomChunkVector());

    const auto chunkMap = makeChunkMap(chunks);

    auto targetChunkIt = chunks.begin() + _random.nextInt64(chunks.size());
    auto intermediateKey = calculateIntermediateShardKey(
        (*targetChunkIt)->getMin(), (*targetChunkIt)->getMax(), /*minKeyProb=*/0.2);

    auto intersectingChunkPtr = chunkMap.findIntersectingChunk(intermediateKey);
    assertEqualChunkInfo(**(targetChunkIt), *intersectingChunkPtr);
}

TEST_F(ChunkMapTest, TestEnumerateOverlappingChunks) {
    ChunkVersion version{{collEpoch(), collTimestamp()}, {1, 0}};

    auto newChunkMap = makeChunkMap(
        {std::make_shared<ChunkInfo>(
             ChunkType{uuid(),
                       ChunkRange{getShardKeyPattern().globalMin(), BSON("a" << 0)},
                       version,
                       kThisShard}),

         std::make_shared<ChunkInfo>(
             ChunkType{uuid(), ChunkRange{BSON("a" << 0), BSON("a" << 100)}, version, kThisShard}),

         std::make_shared<ChunkInfo>(
             ChunkType{uuid(),
                       ChunkRange{BSON("a" << 100), getShardKeyPattern().globalMax()},
                       version,
                       kThisShard})});

    auto min = BSON("a" << -50);
    auto max = BSON("a" << 150);
    int count = 0;
    newChunkMap.forEachOverlappingChunk(min, max, true, [&](const auto& chunk) {
        count++;
        return true;
    });
    ASSERT_EQ(count, 3);

    min = BSON("a" << -50);
    max = BSON("a" << getShardKeyPattern().globalMax());
    count = 0;
    newChunkMap.forEachOverlappingChunk(min, max, false, [&](const auto& chunk) {
        count++;
        return true;
    });
    ASSERT_EQ(count, 3);

    min = BSON("a" << 50);
    max = BSON("a" << 100);
    count = 0;
    newChunkMap.forEachOverlappingChunk(min, max, true, [&](const auto& chunk) {
        count++;
        return true;
    });
    ASSERT_EQ(count, 2);

    min = BSON("a" << 50);
    max = BSON("a" << 100);
    count = 0;
    newChunkMap.forEachOverlappingChunk(min, max, false, [&](const auto& chunk) {
        count++;
        return true;
    });
    ASSERT_EQ(count, 1);
}

TEST_F(ChunkMapTest, ForEachNoShardKey) {
    auto chunks = toChunkInfoPtrVector(genRandomChunkVector());

    const auto chunkMap = makeChunkMap(chunks);

    auto lastChunkIdx = std::max(_random.nextInt64(chunks.size()), static_cast<int64_t>(1));

    int i = 0;
    chunkMap.forEach([&](const auto& chunkInfo) {
        assertEqualChunkInfo(*chunks[i], *chunkInfo);
        return ++i < lastChunkIdx;
    });

    ASSERT_EQ(i, lastChunkIdx);
}

TEST_F(ChunkMapTest, ForEachWithShardKey) {
    auto chunks = toChunkInfoPtrVector(genRandomChunkVector());

    const auto chunkMap = makeChunkMap(chunks);

    auto firstChunkIdx = static_cast<size_t>(_random.nextInt64(chunks.size()));
    const auto& firstChunk = chunks[firstChunkIdx];
    auto skey = calculateIntermediateShardKey(
        firstChunk->getMin(), firstChunk->getMax(), /*minKeyProb=*/0.2);

    size_t i = firstChunkIdx;
    auto lastChunkIdx = firstChunkIdx +
        std::max(_random.nextInt64(chunks.size() - firstChunkIdx), static_cast<int64_t>(1));
    chunkMap.forEach(
        [&](const auto& chunkInfo) {
            assertEqualChunkInfo(*chunks[i], *chunkInfo);
            return ++i < lastChunkIdx;
        },
        skey);

    ASSERT_EQ(i, lastChunkIdx);
}

TEST_F(ChunkMapTest, TestEnumerateOverlappingChunksRandom) {
    auto chunks = toChunkInfoPtrVector(genRandomChunkVector());

    const auto chunkMap = makeChunkMap(chunks);

    auto firstChunkIt = chunks.begin() + _random.nextInt64(chunks.size());
    auto lastChunkIt = firstChunkIt + _random.nextInt64(std::distance(firstChunkIt, chunks.end()));

    auto minBound = calculateIntermediateShardKey(
        (*firstChunkIt)->getMin(), (*firstChunkIt)->getMax(), /*minKeyProb=*/0.2);
    auto maxBound = calculateIntermediateShardKey(
        (*lastChunkIt)->getMin(), (*lastChunkIt)->getMax(), /*minKeyProb=*/0.2);

    auto it = firstChunkIt;
    chunkMap.forEachOverlappingChunk(minBound, maxBound, true, [&](const auto& chunkInfoPtr) {
        assertEqualChunkInfo(**(it++), *chunkInfoPtr);
        return true;
    });
    ASSERT_EQ(0, std::distance(it, std::next(lastChunkIt)));
}

TEST_F(ChunkMapTest, EmptyChunkMapIteration) {
    const ChunkMap chunkMap(collEpoch(), collTimestamp(), 0);
    auto chunkMapIt = chunkMap.begin();
    ASSERT_EQ(chunkMapIt, chunkMap.end());
    ASSERT_THROWS_CODE(chunkMapIt--, AssertionException, 9526304);
    ASSERT_THROWS_CODE(chunkMapIt++, AssertionException, 9526305);
}

TEST_F(ChunkMapTest, TestChunkMapForwardIteration) {
    auto chunks = toChunkInfoPtrVector(genRandomChunkVector());
    const auto chunkMap = makeChunkMap(chunks);

    auto expectedChunkIt = chunks.begin();
    auto chunkMapIt = chunkMap.begin();
    while (expectedChunkIt != chunks.end()) {
        ASSERT_NE(chunkMapIt, chunkMap.end());
        ASSERT_EQ((*chunkMapIt).get(), expectedChunkIt->get());
        chunkMapIt++;
        expectedChunkIt = std::next(expectedChunkIt);
    }
    ASSERT_EQ(chunkMapIt, chunkMap.end());
    // Can't call next() on end().
    ASSERT_THROWS_CODE(chunkMapIt++, AssertionException, 9526305);
}

TEST_F(ChunkMapTest, TestChunkMapReverseIteration) {
    auto chunks = toChunkInfoPtrVector(genRandomChunkVector());
    const auto chunkMap = makeChunkMap(chunks);

    auto expectedChunkIt = chunks.rbegin();
    auto chunkMapIt = --chunkMap.end();
    while (expectedChunkIt != chunks.rend()) {
        ASSERT_NE(chunkMapIt, chunkMap.end());
        ASSERT_EQ((*chunkMapIt).get(), expectedChunkIt->get());
        chunkMapIt--;
        expectedChunkIt = std::next(expectedChunkIt);
    }
    ASSERT_EQ(chunkMapIt, chunkMap.end());
    // Calling prev() on end() returns iterator pointing to second-last element.
    ASSERT_EQ((--chunkMapIt).get().get(), chunks.rbegin()->get());
}

/*
 * Constructing a ChunkMap with chunks that do not cover the entire shard key space fails. The gap
 * is produced by removing a random chunk, which also covers the case of a missing min or max key.
 */
TEST_F(ChunkMapTest, CreateWithMissingChunkFail) {
    auto chunks = genRandomChunkVector(30, /*minNumChunks=*/2);

    // Remove one random chunk to simulate a gap in the shard key space.
    chunks.erase(chunks.begin() + _random.nextInt64(chunks.size()));

    ASSERT_THROWS_CODE(makeChunkMap(toChunkInfoPtrVector(chunks)),
                       DBException,
                       ErrorCodes::ChunkMetadataInconsistency);
}

/*
 * Constructing a ChunkMap with a gap, produced by shrinking the range of a random chunk, fails.
 */
TEST_F(ChunkMapTest, CreateWithChunkGapFail) {
    auto chunks = genRandomChunkVector(30, /*minNumChunks=*/2);

    auto& shrinkedChunk = chunks.at(_random.nextInt64(chunks.size()));
    auto intermediateKey =
        calculateIntermediateShardKey(shrinkedChunk.getMin(), shrinkedChunk.getMax());
    if (_random.nextInt64(2)) {
        // Shrink right bound
        shrinkedChunk.setRange({shrinkedChunk.getMin(), intermediateKey});
    } else {
        // Shrink left bound
        shrinkedChunk.setRange({intermediateKey, shrinkedChunk.getMax()});
    }

    ASSERT_THROWS_CODE(makeChunkMap(toChunkInfoPtrVector(chunks)),
                       DBException,
                       ErrorCodes::ChunkMetadataInconsistency);
}

/*
 * Updating a ChunkMap with a gap, produced by shrinking the range of a random chunk, fails.
 */
TEST_F(ChunkMapTest, UpdateWithChunkGapFail) {
    auto chunks = genRandomChunkVector();

    auto chunkMap = makeChunkMap(toChunkInfoPtrVector(chunks));
    auto collVersion = chunkMap.getVersion();

    auto shrinkedChunk = chunks.at(_random.nextInt64(chunks.size()));
    auto intermediateKey =
        calculateIntermediateShardKey(shrinkedChunk.getMin(), shrinkedChunk.getMax());
    if (_random.nextInt64(2)) {
        // Shrink right bound
        shrinkedChunk.setRange({shrinkedChunk.getMin(), intermediateKey});
    } else {
        // Shrink left bound
        shrinkedChunk.setRange({intermediateKey, shrinkedChunk.getMax()});
    }

    // Bump chunk version
    collVersion.incMajor();
    shrinkedChunk.setVersion(collVersion);

    ASSERT_THROWS_CODE(chunkMap.createMerged({std::make_shared<ChunkInfo>(shrinkedChunk)}),
                       AssertionException,
                       ErrorCodes::ChunkMetadataInconsistency);
}

/*
 * Constructing a ChunkMap with overlapping chunks fails.
 */
TEST_F(ChunkMapTest, CreateWithChunkOverlapFail) {
    auto chunks = genRandomChunkVector(30, /*minNumChunks=*/2);

    auto chunkToExtendIt = chunks.begin() + _random.nextInt64(chunks.size());

    const auto canExtendLeft = chunkToExtendIt > chunks.begin();
    const auto extendRight =
        !canExtendLeft || ((chunkToExtendIt < std::prev(chunks.end())) && _random.nextInt64(2));
    const auto extendLeft = !extendRight;
    if (extendRight) {
        auto newMax = calculateIntermediateShardKey(chunkToExtendIt->getMax(),
                                                    std::next(chunkToExtendIt)->getMax(),
                                                    /*minKeyProb=*/0.0,
                                                    /*maxKeyProb=*/0.1);
        // extend right bound
        chunkToExtendIt->setRange({chunkToExtendIt->getMin(), newMax});
        auto newVersion = chunkToExtendIt->getVersion();
        newVersion.incMajor();
        std::next(chunkToExtendIt)->setVersion(newVersion);
    }

    if (extendLeft) {
        invariant(canExtendLeft);
        auto newMin = calculateIntermediateShardKey(std::prev(chunkToExtendIt)->getMin(),
                                                    chunkToExtendIt->getMin(),
                                                    /*minKeyProb=*/0.1,
                                                    /*maxKeyProb=*/0.0);
        // extend left bound
        chunkToExtendIt->setRange({newMin, chunkToExtendIt->getMax()});
        auto newVersion = chunkToExtendIt->getVersion();
        newVersion.incMajor();
        std::prev(chunkToExtendIt)->setVersion(newVersion);
    }

    ASSERT_THROWS_CODE(makeChunkMap(toChunkInfoPtrVector(chunks)),
                       DBException,
                       ErrorCodes::ChunkMetadataInconsistency);
}

/*
 * Updating a ChunkMap with overlapping chunks fails.
 */
TEST_F(ChunkMapTest, UpdateWithChunkOverlapFail) {
    auto chunks = genRandomChunkVector(30, /*minNumChunks=*/2);

    auto chunkMap = makeChunkMap(toChunkInfoPtrVector(chunks));
    auto collVersion = chunkMap.getVersion();

    auto chunkToExtendIt = chunks.begin() + _random.nextInt64(chunks.size());

    const auto canExtendLeft = chunkToExtendIt > chunks.begin();
    const auto extendRight =
        !canExtendLeft || (chunkToExtendIt < std::prev(chunks.end()) && _random.nextInt64(2));
    const auto extendLeft = !extendRight;
    if (extendRight) {
        auto newMax = calculateIntermediateShardKey(chunkToExtendIt->getMax(),
                                                    std::next(chunkToExtendIt)->getMax());
        // extend right bound
        chunkToExtendIt->setRange({chunkToExtendIt->getMin(), newMax});
    }

    if (extendLeft) {
        invariant(canExtendLeft);
        auto newMin = calculateIntermediateShardKey(std::prev(chunkToExtendIt)->getMin(),
                                                    chunkToExtendIt->getMin());
        // extend left bound
        chunkToExtendIt->setRange({newMin, chunkToExtendIt->getMax()});
    }

    // Bump chunk version
    collVersion.incMajor();
    chunkToExtendIt->setVersion(collVersion);

    ASSERT_THROWS_CODE(chunkMap.createMerged({std::make_shared<ChunkInfo>(*chunkToExtendIt)}),
                       AssertionException,
                       ErrorCodes::ChunkMetadataInconsistency);
}

/*
 * Constructing a ChunkMap whose first chunk does not start at MinKey fails.
 */
TEST_F(ChunkMapTest, CreateWrongMinFail) {
    auto chunks = genRandomChunkVector();

    chunks.begin()->setRange(
        {BSON("a" << std::numeric_limits<int64_t>::min()), chunks.begin()->getMax()});

    ASSERT_THROWS_CODE(makeChunkMap(toChunkInfoPtrVector(chunks)),
                       DBException,
                       ErrorCodes::ChunkMetadataInconsistency);
}

/*
 * Constructing a ChunkMap whose last chunk does not end at MaxKey fails.
 */
TEST_F(ChunkMapTest, CreateWrongMaxFail) {
    auto chunks = genRandomChunkVector();

    chunks.begin()->setRange(
        {chunks.begin()->getMin(), BSON("a" << std::numeric_limits<int64_t>::max())});

    ASSERT_THROWS_CODE(makeChunkMap(toChunkInfoPtrVector(chunks)),
                       DBException,
                       ErrorCodes::ChunkMetadataInconsistency);
}

class ChunkMapWithGapsTest : public unittest::Test {
public:
    const KeyPattern& getShardKeyPattern() const {
        return _shardKeyPattern;
    }

    const UUID& uuid() const {
        return _uuid;
    }

    const OID& collEpoch() const {
        return _epoch;
    }

    const Timestamp& collTimestamp() const {
        return _collTimestamp;
    }

    const ChunkVersion nextCollVersion() {
        return ChunkVersion{{_epoch, _collTimestamp}, {majorVersion++, minorVersion}};
    }

    std::vector<std::shared_ptr<ChunkInfo>> chunksForShard(const ShardId& shardId,
                                                           const ChunkMap& chunkMap) {
        std::vector<std::shared_ptr<ChunkInfo>> chunks;
        for (auto it = chunkMap.begin(); it != chunkMap.end(); it++) {
            auto chunkInfo = it.get();
            if (chunkInfo->getShardId() == shardId) {
                chunks.push_back(it.get());
            }
        }
        return chunks;
    }

    ChunkMap makeChunkMap(const std::vector<std::shared_ptr<ChunkInfo>>& chunks) const {
        const auto chunkBucketSize =
            static_cast<size_t>(_random.nextInt64(chunks.size() * 1.2) + 1);
        return ChunkMap{collEpoch(), collTimestamp(), chunkBucketSize}.createMerged(chunks);
    }

    ChunkMap makeChunkMapWithGaps(const std::vector<std::shared_ptr<ChunkInfo>>& chunks) const {
        const auto chunkBucketSize =
            static_cast<size_t>(_random.nextInt64(chunks.size() * 1.2) + 1);
        return ChunkMap{collEpoch(), collTimestamp(), chunkBucketSize, true}.createMerged(chunks);
    }

    std::vector<ChunkType> genRandomChunkVector(size_t maxNumChunks = 30,
                                                size_t minNumChunks = 1) const {
        return chunks_test_util::genRandomChunkVector(
            _uuid, _epoch, _collTimestamp, maxNumChunks, minNumChunks);
    }

    ChunkVersion version(uint32_t major, uint32_t minor) const {
        return ChunkVersion{{_epoch, _collTimestamp}, {major, minor}};
    }

    std::shared_ptr<ChunkInfo> makeChunkInfo(const BSONObj& min,
                                             const BSONObj& max,
                                             const ChunkVersion& chunkVersion,
                                             const ShardId& shard = kThisShard) const {
        return std::make_shared<ChunkInfo>(
            ChunkType{_uuid, ChunkRange{min, max}, chunkVersion, shard});
    }

    BSONObj key(int value) const {
        return BSON("a" << value);
    }

private:
    KeyPattern _shardKeyPattern{chunks_test_util::kShardKeyPattern};
    const UUID _uuid = UUID::gen();
    const OID _epoch{OID::gen()};
    const Timestamp _collTimestamp{1, 1};
    uint32_t majorVersion = 1;
    uint32_t minorVersion = 0;
};

TEST_F(ChunkMapWithGapsTest, TestChunkFillingTheGapInsertion) {
    std::vector<std::shared_ptr<ChunkInfo>> chunks = {
        std::make_shared<ChunkInfo>(ChunkType{
            uuid(), ChunkRange{BSON("a" << -100), BSON("a" << 0)}, nextCollVersion(), kThisShard}),
        std::make_shared<ChunkInfo>(ChunkType{uuid(),
                                              ChunkRange{BSON("a" << 100), BSON("a" << 200)},
                                              nextCollVersion(),
                                              kThisShard})};
    auto chunkMap = makeChunkMapWithGaps(chunks);

    auto betweenGapChunk = std::make_shared<ChunkInfo>(ChunkType{
        uuid(), ChunkRange{BSON("a" << 25), BSON("a" << 50)}, nextCollVersion(), kThisShard});
    auto leftGapChunk = std::make_shared<ChunkInfo>(ChunkType{
        uuid(), ChunkRange{BSON("a" << -250), BSON("a" << -200)}, nextCollVersion(), kThisShard});
    auto rightGapChunk = std::make_shared<ChunkInfo>(ChunkType{
        uuid(), ChunkRange{BSON("a" << 300), BSON("a" << 350)}, nextCollVersion(), kThisShard});

    chunkMap = chunkMap.createMerged({leftGapChunk, betweenGapChunk, rightGapChunk});

    validateChunkMap(chunkMap,
                     {leftGapChunk, chunks[0], betweenGapChunk, chunks[1], rightGapChunk});
}

TEST_F(ChunkMapWithGapsTest, TestChunkPerfectlyFillingTheGapInsertion) {
    std::vector<std::shared_ptr<ChunkInfo>> chunks = {
        std::make_shared<ChunkInfo>(ChunkType{
            uuid(), ChunkRange{BSON("a" << -100), BSON("a" << 0)}, nextCollVersion(), kThisShard}),
        std::make_shared<ChunkInfo>(ChunkType{uuid(),
                                              ChunkRange{BSON("a" << 100), BSON("a" << 200)},
                                              nextCollVersion(),
                                              kThisShard})};
    auto chunkMap = makeChunkMapWithGaps(chunks);

    auto betweenGapChunk = std::make_shared<ChunkInfo>(ChunkType{
        uuid(), ChunkRange{BSON("a" << 0), BSON("a" << 100)}, nextCollVersion(), kThisShard});
    auto leftGapChunk = std::make_shared<ChunkInfo>(
        ChunkType{uuid(),
                  ChunkRange{getShardKeyPattern().globalMin(), BSON("a" << -100)},
                  nextCollVersion(),
                  kThisShard});
    auto rightGapChunk = std::make_shared<ChunkInfo>(
        ChunkType{uuid(),
                  ChunkRange{BSON("a" << 200), getShardKeyPattern().globalMax()},
                  nextCollVersion(),
                  kThisShard});

    chunkMap = chunkMap.createMerged({leftGapChunk, betweenGapChunk, rightGapChunk});

    validateChunkMap(chunkMap,
                     {leftGapChunk, chunks[0], betweenGapChunk, chunks[1], rightGapChunk});
}

TEST_F(ChunkMapWithGapsTest, TestSupersetChunkInsertion) {
    std::vector<std::shared_ptr<ChunkInfo>> chunks = {
        std::make_shared<ChunkInfo>(ChunkType{
            uuid(), ChunkRange{BSON("a" << -100), BSON("a" << 0)}, nextCollVersion(), kThisShard}),
        std::make_shared<ChunkInfo>(ChunkType{uuid(),
                                              ChunkRange{BSON("a" << 100), BSON("a" << 200)},
                                              nextCollVersion(),
                                              kThisShard})};
    auto chunkMap = makeChunkMapWithGaps(chunks);

    auto supersetChunk = std::make_shared<ChunkInfo>(ChunkType{
        uuid(), ChunkRange{BSON("a" << -200), BSON("a" << 50)}, nextCollVersion(), kThisShard});

    chunkMap = chunkMap.createMerged({supersetChunk});

    validateChunkMap(chunkMap, {supersetChunk, chunks[1]});
}

TEST_F(ChunkMapWithGapsTest, TestSubsetChunkInsertion) {
    std::vector<std::shared_ptr<ChunkInfo>> chunks = {
        std::make_shared<ChunkInfo>(ChunkType{
            uuid(), ChunkRange{BSON("a" << -100), BSON("a" << 0)}, nextCollVersion(), kThisShard}),
        std::make_shared<ChunkInfo>(ChunkType{uuid(),
                                              ChunkRange{BSON("a" << 100), BSON("a" << 200)},
                                              nextCollVersion(),
                                              kThisShard})};
    auto chunkMap = makeChunkMapWithGaps(chunks);

    auto subsetChunk = std::make_shared<ChunkInfo>(ChunkType{
        uuid(), ChunkRange{BSON("a" << -75), BSON("a" << -25)}, nextCollVersion(), kThisShard});

    chunkMap = chunkMap.createMerged({subsetChunk});

    validateChunkMap(chunkMap, {subsetChunk, chunks[1]});
}

TEST_F(ChunkMapWithGapsTest, TestIntersectingChunkInsertion) {
    std::vector<std::shared_ptr<ChunkInfo>> chunks = {
        std::make_shared<ChunkInfo>(ChunkType{
            uuid(), ChunkRange{BSON("a" << -100), BSON("a" << 0)}, nextCollVersion(), kThisShard}),
        std::make_shared<ChunkInfo>(ChunkType{uuid(),
                                              ChunkRange{BSON("a" << 100), BSON("a" << 200)},
                                              nextCollVersion(),
                                              kThisShard})};
    auto chunkMap = makeChunkMapWithGaps(chunks);

    auto intersectingChunk = std::make_shared<ChunkInfo>(ChunkType{
        uuid(), ChunkRange{BSON("a" << -150), BSON("a" << -50)}, nextCollVersion(), kThisShard});

    chunkMap = chunkMap.createMerged({intersectingChunk});

    // always prefer chunk with the new version in case of intersection
    validateChunkMap(chunkMap, {intersectingChunk, chunks[1]});
}

TEST_F(ChunkMapWithGapsTest, TestFindIntersectingShardKeysWorks) {
    auto chunkVector = toChunkInfoPtrVector(genRandomChunkVector(10, 10));
    auto chunks = chunkVector;
    auto chunkMapWithoutGaps = makeChunkMap(chunkVector);

    // derive a chunk map from previous one with gaps in the beginning, middle and the end
    std::set<std::shared_ptr<ChunkInfo>> chunkGaps;
    chunkGaps.insert(chunks[0]);
    chunkGaps.insert(chunks[4]);
    chunkGaps.insert(chunks[chunks.size() - 1]);

    chunks.erase(chunks.begin() + 4);
    chunks.erase(chunks.begin());
    chunks.erase(chunks.end() - 1);

    auto chunkMapWithGaps = makeChunkMapWithGaps(chunks);

    for (auto it = chunkMapWithoutGaps.begin(); it != chunkMapWithoutGaps.end(); it++) {
        auto chunk = *it;
        auto intermediateShardKey = calculateIntermediateShardKey(chunk->getMin(), chunk->getMax());
        auto chunkWithoutGapsItForIntermediate = chunkMapWithoutGaps.find(intermediateShardKey);
        auto chunkWithoutGapsItForMin = chunkMapWithoutGaps.find(chunk->getMin());
        auto chunkWithGapsItForIntermediate = chunkMapWithGaps.find(intermediateShardKey);
        auto chunkWithGapsItForMin = chunkMapWithGaps.find(chunk->getMin());
        if (chunkGaps.contains(chunk)) {
            ASSERT_EQ(chunkWithGapsItForIntermediate, chunkMapWithGaps.end());
            ASSERT_EQ(chunkWithGapsItForMin, chunkMapWithGaps.end());
        } else {
            ASSERT_EQ(*chunkWithGapsItForIntermediate, *chunkWithoutGapsItForIntermediate);
            ASSERT_EQ(*chunkWithGapsItForMin, *chunkWithoutGapsItForMin);
        }
    }
}

TEST_F(ChunkMapWithGapsTest, TestNewShardChunkMigration) {
    auto chunkToMigrate = ChunkType{
        uuid(), ChunkRange{BSON("a" << -100), BSON("a" << 0)}, nextCollVersion(), kThisShard};
    std::vector<std::shared_ptr<ChunkInfo>> chunks = {
        std::make_shared<ChunkInfo>(chunkToMigrate),
        std::make_shared<ChunkInfo>(ChunkType{
            uuid(), ChunkRange{BSON("a" << 100), BSON("a" << 200)}, nextCollVersion(), kThisShard}),
    };
    auto chunkMap = makeChunkMapWithGaps(chunks);

    auto chunkVersion = chunkToMigrate.getVersion();
    chunkVersion.incMajor();
    chunkToMigrate.setVersion(chunkVersion);
    chunkToMigrate.setShard(kAnotherShard);

    auto migratedChunk = std::make_shared<ChunkInfo>(chunkToMigrate);
    chunkMap = chunkMap.createMerged({migratedChunk});

    validateChunkMap(chunkMap, {migratedChunk, chunks[1]}, true);

    ASSERT_EQ(chunksForShard(kThisShard, chunkMap).at(0), chunks[1]);
    ASSERT_EQ(chunksForShard(kAnotherShard, chunkMap).at(0), migratedChunk);
}

TEST_F(ChunkMapWithGapsTest, MoveRangeWithControlChunkAndTrailingGap) {
    const auto& recipient = kThisShard;
    const auto& donor = kAnotherShard;
    const Timestamp recipientOwnedControlSince(2, 0);
    const Timestamp donorOwnedControlSince(3, 0);
    ChunkType controlChunk{uuid(), ChunkRange{key(50), key(100)}, version(2, 0), donor};
    controlChunk.setOnCurrentShardSince(donorOwnedControlSince);
    controlChunk.setHistory({ChunkHistory(donorOwnedControlSince, donor),
                             ChunkHistory(recipientOwnedControlSince, recipient)});

    const auto oldControl = std::make_shared<ChunkInfo>(controlChunk);
    const auto chunk100To150 = makeChunkInfo(key(100), key(150), version(1, 1), recipient);
    const auto chunk300To350 = makeChunkInfo(key(300), key(350), version(1, 2), recipient);
    const auto chunk350To400 = makeChunkInfo(key(350), key(400), version(1, 3), recipient);
    const auto recipientMap =
        ChunkMap{collEpoch(), collTimestamp(), 2, true /* allowGaps */}.createMerged(
            {oldControl, chunk100To150, chunk300To350, chunk350To400});

    const auto& vectors = recipientMap.getChunkVectorMap();
    ASSERT_EQ(vectors.size(), 2);
    ASSERT_EQ(vectors.begin()->first, chunk100To150->getMaxKeyString());
    ASSERT_EQ(vectors.rbegin()->first, chunk350To400->getMaxKeyString());
    ASSERT(!recipientMap.findIntersectingChunk(key(450)));

    const Timestamp moveTime(4, 0);
    ChunkType migratedChunk{uuid(), ChunkRange{key(450), key(500)}, version(3, 0), recipient};
    migratedChunk.setOnCurrentShardSince(moveTime);
    migratedChunk.setHistory(
        {ChunkHistory(moveTime, recipient), ChunkHistory(Timestamp(2, 0), donor)});
    controlChunk.setVersion(version(3, 1));
    ASSERT(controlChunk.isOwnedNowOrHistoricallyBy(recipient));

    // One moveRange delivers both updates to the recipient. They are ordered by range, so
    // the merge replaces the control chunk in the first vector before appending the migration
    // beyond the last vector.
    const auto bumpedControl = std::make_shared<ChunkInfo>(controlChunk);
    const auto migrated = std::make_shared<ChunkInfo>(migratedChunk);
    const auto updated = recipientMap.createMerged({bumpedControl, migrated});

    validateChunkMap(updated,
                     {bumpedControl, chunk100To150, chunk300To350, chunk350To400, migrated});
    ASSERT(!updated.findIntersectingChunk(key(425)));
}

TEST_F(ChunkMapWithGapsTest, TestOldShardChunkMigration) {
    ChunkVersion version{{collEpoch(), collTimestamp()}, {2, 1}};
    auto chunkToMigrate =
        ChunkType{uuid(), ChunkRange{BSON("a" << -100), BSON("a" << 0)}, version, kThisShard};
    auto chunkToStay =
        ChunkType{uuid(), ChunkRange{BSON("a" << 100), BSON("a" << 200)}, version, kThisShard};
    std::vector<std::shared_ptr<ChunkInfo>> chunks = {
        std::make_shared<ChunkInfo>(chunkToMigrate),
        std::make_shared<ChunkInfo>(chunkToStay),
    };
    auto chunkMap = makeChunkMapWithGaps(chunks);

    auto olderChunkVersion = ChunkVersion{{collEpoch(), collTimestamp()}, {1, 1}};
    chunkToMigrate.setVersion(olderChunkVersion);
    chunkToMigrate.setShard(kAnotherShard);

    auto migratedChunk = std::make_shared<ChunkInfo>(chunkToMigrate);

    // insertion of older versions are throwing
    ASSERT_THROWS_CODE(chunkMap.createMerged({migratedChunk}), AssertionException, 626840);
}

// Splitting an owned chunk into several pieces leaves the surrounding gaps untouched.
TEST_F(ChunkMapWithGapsTest, SplitWithinOwnedRangePreservesGaps) {
    auto chunkMap = makeChunkMapWithGaps({makeChunkInfo(key(0), key(10), version(1, 0)),
                                          makeChunkInfo(key(20), key(30), version(1, 1))});

    // Split [0, 10) into [0, 3), [3, 7), [7, 10) (minor-version bumps, same owner).
    auto updated = chunkMap.createMerged({makeChunkInfo(key(0), key(3), version(1, 2)),
                                          makeChunkInfo(key(3), key(7), version(1, 3)),
                                          makeChunkInfo(key(7), key(10), version(1, 4))});

    ASSERT_EQ(updated.size(), 4);
    ASSERT_EQ(updated.getVersion(), version(1, 4));
    ASSERT(updated.findIntersectingChunk(key(5)));
    ASSERT(updated.findIntersectingChunk(key(25)));
    // The gap between the owned ranges is preserved.
    ASSERT(!updated.findIntersectingChunk(key(15)));
}

// One incoming chunk that overlaps several existing chunks replaces them all (a merge). The gaps
// around the merged range stay.
TEST_F(ChunkMapWithGapsTest, MergeOverlappingMultipleChunks) {
    auto chunkMap = makeChunkMapWithGaps({makeChunkInfo(key(0), key(3), version(1, 0)),
                                          makeChunkInfo(key(3), key(7), version(1, 1)),
                                          makeChunkInfo(key(7), key(10), version(1, 2)),
                                          makeChunkInfo(key(20), key(30), version(1, 3))});
    ASSERT_EQ(chunkMap.size(), 4);

    // One chunk covering [0, 10) overlaps the three smaller chunks and merges them.
    auto updated = chunkMap.createMerged({makeChunkInfo(key(0), key(10), version(2, 0))});

    ASSERT_EQ(updated.size(), 2);
    ASSERT_EQ(updated.getVersion(), version(2, 0));
    auto merged = updated.findIntersectingChunk(key(5));
    ASSERT(merged);
    ASSERT_EQ(merged->getLastmod(), version(2, 0));
    ASSERT(!updated.findIntersectingChunk(key(15)));
}

// A split whose pieces change ownership: half of [0, 10) stays on this shard and the other half
// moves to another shard, in a single update.
TEST_F(ChunkMapWithGapsTest, SplitWithOwnershipChange) {
    auto chunkMap = makeChunkMapWithGaps({makeChunkInfo(key(0), key(10), version(1, 0)),
                                          makeChunkInfo(key(20), key(30), version(1, 1))});

    auto updated =
        chunkMap.createMerged({makeChunkInfo(key(0), key(5), version(2, 0), kThisShard),
                               makeChunkInfo(key(5), key(10), version(2, 1), kAnotherShard)});

    ASSERT_EQ(updated.size(), 3);
    ASSERT_EQ(updated.findIntersectingChunk(key(2))->getShardId(), kThisShard);
    ASSERT_EQ(updated.findIntersectingChunk(key(7))->getShardId(), kAnotherShard);
    ASSERT_EQ(updated.findIntersectingChunk(key(25))->getShardId(), kThisShard);
    ASSERT(!updated.findIntersectingChunk(key(15)));
    ASSERT_EQ(getShardVersionMap(updated).size(), 2);
}

// Shrinking a chunk opens a gap where it used to reach. A complete map rejects this; a gap map
// allows it.
TEST_F(ChunkMapWithGapsTest, ShrinkChunkCreatesGapDoesNotThrow) {
    auto chunkMap = makeChunkMapWithGaps({makeChunkInfo(key(0), key(10), version(1, 0)),
                                          makeChunkInfo(key(20), key(30), version(1, 1))});

    // Shrink [0, 10) to [0, 8), opening a gap at [8, 10).
    auto updated = chunkMap.createMerged({makeChunkInfo(key(0), key(8), version(2, 0))});

    ASSERT_EQ(updated.size(), 2);
    ASSERT(updated.findIntersectingChunk(key(5)));
    // The newly opened gap is not present.
    ASSERT(!updated.findIntersectingChunk(key(9)));
    ASSERT(updated.findIntersectingChunk(key(25)));
}

// An incoming chunk whose boundaries fall inside existing chunks drops every overlapped old chunk
// wholesale (old chunks are never trimmed), leaving gaps on either side of the new chunk.
TEST_F(ChunkMapWithGapsTest, InteriorBoundariesDropOverlappedChunks) {
    auto chunkMap = makeChunkMapWithGaps({makeChunkInfo(key(0), key(10), version(1, 0)),
                                          makeChunkInfo(key(10), key(20), version(1, 1)),
                                          makeChunkInfo(key(20), key(30), version(1, 2))});

    // [5, 15) partially overlaps [0, 10) and [10, 20); neither boundary matches an existing one.
    auto updated = chunkMap.createMerged({makeChunkInfo(key(5), key(15), version(2, 0))});

    ASSERT_EQ(updated.size(), 2);  // [5, 15) and the surviving [20, 30)
    ASSERT_EQ(updated.getVersion(), version(2, 0));
    ASSERT(!updated.findIntersectingChunk(key(2)));  // gap opened on the left
    ASSERT(updated.findIntersectingChunk(key(7)));   // the new chunk
    ASSERT(updated.findIntersectingChunk(key(12)));
    ASSERT(!updated.findIntersectingChunk(key(17)));  // gap opened on the right
    ASSERT(updated.findIntersectingChunk(key(25)));   // untouched old chunk
}

// Inserting a chunk strictly contained within a larger existing chunk drops the whole enclosing
// chunk (no trimming), leaving the inner chunk surrounded by gaps.
TEST_F(ChunkMapWithGapsTest, InnerChunkDropsEnclosingChunk) {
    auto chunkMap = makeChunkMapWithGaps({makeChunkInfo(key(0), key(100), version(1, 0))});
    ASSERT_EQ(chunkMap.size(), 1);

    // [10, 20) is wholly inside [0, 100); the enclosing chunk overlaps it and is discarded.
    auto updated = chunkMap.createMerged({makeChunkInfo(key(10), key(20), version(2, 0))});

    ASSERT_EQ(updated.size(), 1);  // only [10, 20) remains
    ASSERT_EQ(updated.getVersion(), version(2, 0));
    ASSERT(!updated.findIntersectingChunk(key(5)));   // gap before
    ASSERT(updated.findIntersectingChunk(key(15)));   // the inner chunk
    ASSERT(!updated.findIntersectingChunk(key(50)));  // [0, 100) is gone, not trimmed
}

// Merging coalesces the contiguous chunks a shard owns. Ranges separated by a gap stay independent.
TEST_F(ChunkMapWithGapsTest, MergeAllContiguousOwnedChunks) {
    auto chunkMap = makeChunkMapWithGaps({makeChunkInfo(key(0), key(5), version(1, 0)),
                                          makeChunkInfo(key(5), key(10), version(1, 1)),
                                          makeChunkInfo(key(20), key(30), version(1, 2))});
    ASSERT_EQ(chunkMap.size(), 3);

    // Merge the contiguous [0, 5) + [5, 10) into [0, 10); the separated range is left alone.
    auto updated = chunkMap.createMerged({makeChunkInfo(key(0), key(10), version(2, 0))});

    ASSERT_EQ(updated.size(), 2);
    ASSERT(updated.findIntersectingChunk(key(7)));
    ASSERT(updated.findIntersectingChunk(key(25)));
    ASSERT(!updated.findIntersectingChunk(key(15)));
}

// An update with no changed chunks is a no-op and leaves the map and its gaps unchanged.
TEST_F(ChunkMapWithGapsTest, EmptyChangedChunksIsNoOp) {
    auto chunkMap = makeChunkMapWithGaps({makeChunkInfo(key(0), key(10), version(1, 0)),
                                          makeChunkInfo(key(20), key(30), version(1, 1))});

    auto updated = chunkMap.createMerged({});

    ASSERT_EQ(updated.size(), 2);
    ASSERT_EQ(updated.getVersion(), version(1, 1));
    ASSERT(updated.findIntersectingChunk(key(5)));
    ASSERT(updated.findIntersectingChunk(key(25)));
    ASSERT(!updated.findIntersectingChunk(key(15)));
}

// A gap map whose first chunk does not start at MinKey can still be updated.
TEST_F(ChunkMapWithGapsTest, FirstChunkNotAtMinKey) {
    auto chunkMap = makeChunkMapWithGaps({makeChunkInfo(key(5), key(10), version(1, 0)),
                                          makeChunkInfo(key(20), key(30), version(1, 1))});

    // Split the first owned chunk, which begins after MinKey.
    auto updated = chunkMap.createMerged({makeChunkInfo(key(5), key(7), version(2, 0)),
                                          makeChunkInfo(key(7), key(10), version(2, 1))});

    ASSERT_EQ(updated.size(), 3);
    ASSERT(updated.findIntersectingChunk(key(6)));
    ASSERT(updated.findIntersectingChunk(key(8)));
    // The leading gap before the first chunk is preserved.
    ASSERT(!updated.findIntersectingChunk(key(2)));
}

// A gap map whose last chunk does not end at MaxKey can still be updated.
TEST_F(ChunkMapWithGapsTest, LastChunkNotAtMaxKey) {
    auto chunkMap = makeChunkMapWithGaps({makeChunkInfo(key(0), key(10), version(1, 0)),
                                          makeChunkInfo(key(20), key(30), version(1, 1))});

    // Split the last owned chunk, which ends before MaxKey.
    auto updated = chunkMap.createMerged({makeChunkInfo(key(20), key(25), version(2, 0)),
                                          makeChunkInfo(key(25), key(30), version(2, 1))});

    ASSERT_EQ(updated.size(), 3);
    ASSERT(updated.findIntersectingChunk(key(22)));
    ASSERT(updated.findIntersectingChunk(key(27)));
    // The trailing gap after the last chunk is preserved.
    ASSERT(!updated.findIntersectingChunk(key(35)));
}

// A single update can touch several separate regions at once: here it splits one owned range and
// fills a separate gap in the same call.
TEST_F(ChunkMapWithGapsTest, MultipleDisjointRegionsInOneCall) {
    auto chunkMap = makeChunkMapWithGaps({makeChunkInfo(key(0), key(10), version(1, 0)),
                                          makeChunkInfo(key(20), key(30), version(1, 1))});

    auto updated = chunkMap.createMerged({makeChunkInfo(key(0), key(5), version(2, 0)),
                                          makeChunkInfo(key(5), key(10), version(2, 1)),
                                          makeChunkInfo(key(10), key(20), version(2, 2))});

    ASSERT_EQ(updated.size(), 4);
    ASSERT(updated.findIntersectingChunk(key(2)));
    ASSERT(updated.findIntersectingChunk(key(7)));
    // The former gap [10, 20) is now present.
    ASSERT(updated.findIntersectingChunk(key(15)));
    ASSERT(updated.findIntersectingChunk(key(25)));
    ASSERT(!updated.findIntersectingChunk(key(-5)));
    ASSERT(!updated.findIntersectingChunk(key(35)));
}

// An update chunk that spans a gap absorbs it: createMerged cannot tell the spanned range belongs
// to another shard. Callers must never produce a chunk that crosses a range they do not own. This
// documents the current behavior.
TEST_F(ChunkMapWithGapsTest, ChunkSpanningGapAbsorbsIt) {
    auto chunkMap = makeChunkMapWithGaps({makeChunkInfo(key(0), key(10), version(1, 0)),
                                          makeChunkInfo(key(20), key(30), version(1, 1))});
    ASSERT(!chunkMap.findIntersectingChunk(key(15)));

    // [0, 30) overlaps both owned chunks and spans the gap [10, 20) between them.
    auto updated = chunkMap.createMerged({makeChunkInfo(key(0), key(30), version(2, 0))});

    ASSERT_EQ(updated.size(), 1);
    // The previously absent range is now covered (incorrectly, ownership-wise).
    ASSERT(updated.findIntersectingChunk(key(15)));
}

// Random stress test: build a partial map from a random subset of a fixed key grid (leaving random
// gaps), then apply random in-place splits to the owned chunks. Splits never cross a gap, so the
// set of owned cells stays the same. Checks that updates never throw and that owned cells stay
// present while gap cells stay absent.
TEST_F(ChunkMapWithGapsTest, RandomGapUpdatesNeverThrow) {
    static constexpr int kNumCells = 10;
    static constexpr int kCellWidth = 10;

    // Randomly pick which grid cells this shard owns, keeping at least one owned cell and one gap.
    std::vector<bool> ownedCell(kNumCells);
    for (int i = 0; i < kNumCells; ++i) {
        ownedCell[i] = _random.nextInt64(2) == 0;
    }
    if (std::all_of(ownedCell.begin(), ownedCell.end(), [](bool b) { return b; })) {
        ownedCell[_random.nextInt64(kNumCells)] = false;
    }
    if (std::none_of(ownedCell.begin(), ownedCell.end(), [](bool b) { return b; })) {
        ownedCell[_random.nextInt64(kNumCells)] = true;
    }

    std::vector<std::shared_ptr<ChunkInfo>> initialChunks;
    for (int i = 0; i < kNumCells; ++i) {
        if (ownedCell[i]) {
            initialChunks.push_back(makeChunkInfo(key(i * kCellWidth),
                                                  key((i + 1) * kCellWidth),
                                                  version(1, static_cast<uint32_t>(i))));
        }
    }

    auto chunkMap = makeChunkMapWithGaps(initialChunks);

    // Run a random number of split rounds. Each round splits one owned chunk in half, within its
    // own range, so no gap is ever crossed.
    const int rounds = 1 + _random.nextInt32(5);
    for (int r = 0; r < rounds; ++r) {
        std::vector<std::pair<int, int>> splittable;
        chunkMap.forEach([&](const auto& chunkInfo) {
            if (chunkInfo->getShardId() == kThisShard) {
                const int lo = chunkInfo->getMin()["a"].numberInt();
                const int hi = chunkInfo->getMax()["a"].numberInt();
                if (hi - lo >= 2) {
                    splittable.emplace_back(lo, hi);
                }
            }
            return true;
        });
        if (splittable.empty()) {
            break;
        }

        const auto [lo, hi] = splittable[_random.nextInt64(splittable.size())];
        const int mid = lo + (hi - lo) / 2;
        auto v1 = chunkMap.getVersion();
        v1.incMinor();
        auto v2 = v1;
        v2.incMinor();
        chunkMap = chunkMap.createMerged(
            {makeChunkInfo(key(lo), key(mid), v1), makeChunkInfo(key(mid), key(hi), v2)});
    }

    // The splits must not change which cells are owned and which are gaps.
    for (int i = 0; i < kNumCells; ++i) {
        const auto found = chunkMap.findIntersectingChunk(key(i * kCellWidth + kCellWidth / 2));
        ASSERT_EQ(static_cast<bool>(found), static_cast<bool>(ownedCell[i])) << "cell " << i;
        if (found) {
            ASSERT_EQ(found->getShardId(), kThisShard);
        }
    }
}

TEST_F(ChunkMapWithGapsTest, ForEachFromStartKeyInGap) {
    const auto chunkMap =
        ChunkMap{collEpoch(), collTimestamp(), 4 /* chunkVectorSize */, true /* allowGaps */}
            .createMerged({makeChunkInfo(key(0), key(10), version(1, 0)),
                           makeChunkInfo(key(20), key(30), version(1, 1)),
                           makeChunkInfo(key(40), key(50), version(1, 2))});
    ASSERT_EQ(chunkMap.getChunkVectorMap().size(), 1);

    const auto minsFrom = [&](int startKey) {
        std::vector<int> mins;
        chunkMap.forEach(
            [&](const auto& chunkInfo) {
                mins.push_back(chunkInfo->getMin()["a"].numberInt());
                return true;
            },
            key(startKey));
        return mins;
    };

    ASSERT_EQ(minsFrom(-5), (std::vector<int>{0, 20, 40}));
    ASSERT_EQ(minsFrom(15), (std::vector<int>{20, 40}));
    ASSERT_EQ(minsFrom(25), (std::vector<int>{20, 40}));
    ASSERT_EQ(minsFrom(35), (std::vector<int>{40}));
    ASSERT_EQ(minsFrom(55), (std::vector<int>{}));
}

TEST_F(ChunkMapWithGapsTest, ForEachOverlappingChunkWithBoundsInGaps) {
    const ChunkMap::ChunkVector chunks{makeChunkInfo(key(0), key(10), version(1, 0)),
                                       makeChunkInfo(key(20), key(30), version(1, 1)),
                                       makeChunkInfo(key(40), key(50), version(1, 2))};
    // Exercise the same gaps both between buckets and within a single bucket.
    for (size_t bucketSize : {1, 4}) {
        const auto chunkMap =
            ChunkMap{collEpoch(), collTimestamp(), bucketSize, /*allowGaps=*/true}.createMerged(
                chunks);

        const auto overlappingMins = [&](int min, int max, bool isMaxInclusive) {
            std::vector<int> mins;
            chunkMap.forEachOverlappingChunk(
                key(min), key(max), isMaxInclusive, [&](const auto& chunkInfo) {
                    mins.push_back(chunkInfo->getMin()["a"].numberInt());
                    return true;
                });
            return mins;
        };

        for (bool isMaxInclusive : {true, false}) {
            // Min bound in a gap.
            ASSERT_EQ(overlappingMins(-5, 5, isMaxInclusive), (std::vector<int>{0}));
            ASSERT_EQ(overlappingMins(15, 25, isMaxInclusive), (std::vector<int>{20}));
            ASSERT_EQ(overlappingMins(15, 45, isMaxInclusive), (std::vector<int>{20, 40}));
            // Max bound in a gap.
            ASSERT_EQ(overlappingMins(5, 15, isMaxInclusive), (std::vector<int>{0}));
            ASSERT_EQ(overlappingMins(5, 35, isMaxInclusive), (std::vector<int>{0, 20}));
            // Both bounds in gaps.
            ASSERT_EQ(overlappingMins(12, 18, isMaxInclusive), (std::vector<int>{}));
            ASSERT_EQ(overlappingMins(15, 35, isMaxInclusive), (std::vector<int>{20}));
            ASSERT_EQ(overlappingMins(-5, 55, isMaxInclusive), (std::vector<int>{0, 20, 40}));
        }

        // Both ends coincide with gap edges: 10 is exclusive in [0, 10), 20 starts [20, 30).
        ASSERT_EQ(overlappingMins(10, 20, false), (std::vector<int>{}));
        ASSERT_EQ(overlappingMins(10, 20, true), (std::vector<int>{20}));
        ASSERT_EQ(overlappingMins(5, 20, true), (std::vector<int>{0, 20}));
        ASSERT_EQ(overlappingMins(5, 20, false), (std::vector<int>{0}));
    }
}

// Range scans over a map made of several multi-chunk vectors, with gaps both inside the vectors and
// between them.
TEST_F(ChunkMapWithGapsTest, RangeScansWithGapsInsideAndBetweenChunkVectors) {
    // Vectors: { [0, 10) [20, 30) } { [40, 50) [60, 70) } { [80, 90) [100, 110) }
    const auto chunkMap =
        ChunkMap{collEpoch(), collTimestamp(), 2 /* chunkVectorSize */, true /* allowGaps */}
            .createMerged({makeChunkInfo(key(0), key(10), version(1, 0)),
                           makeChunkInfo(key(20), key(30), version(1, 1)),
                           makeChunkInfo(key(40), key(50), version(1, 2)),
                           makeChunkInfo(key(60), key(70), version(1, 3)),
                           makeChunkInfo(key(80), key(90), version(1, 4)),
                           makeChunkInfo(key(100), key(110), version(1, 5))});
    ASSERT_EQ(chunkMap.getChunkVectorMap().size(), 3);

    const auto minsFrom = [&](int startKey) {
        std::vector<int> mins;
        chunkMap.forEach(
            [&](const auto& chunkInfo) {
                mins.push_back(chunkInfo->getMin()["a"].numberInt());
                return true;
            },
            key(startKey));
        return mins;
    };

    // Start key in a gap inside the first, a middle and the last vector.
    ASSERT_EQ(minsFrom(15), (std::vector<int>{20, 40, 60, 80, 100}));
    ASSERT_EQ(minsFrom(55), (std::vector<int>{60, 80, 100}));
    ASSERT_EQ(minsFrom(95), (std::vector<int>{100}));
    // Start key in a gap between two vectors.
    ASSERT_EQ(minsFrom(35), (std::vector<int>{40, 60, 80, 100}));
    ASSERT_EQ(minsFrom(75), (std::vector<int>{80, 100}));
    // Start key past the last chunk.
    ASSERT_EQ(minsFrom(115), (std::vector<int>{}));

    const auto overlappingMins = [&](int min, int max, bool isMaxInclusive) {
        std::vector<int> mins;
        chunkMap.forEachOverlappingChunk(
            key(min), key(max), isMaxInclusive, [&](const auto& chunkInfo) {
                mins.push_back(chunkInfo->getMin()["a"].numberInt());
                return true;
            });
        return mins;
    };

    for (bool isMaxInclusive : {true, false}) {
        // Bounds in gaps inside vectors.
        ASSERT_EQ(overlappingMins(15, 85, isMaxInclusive), (std::vector<int>{20, 40, 60, 80}));
        ASSERT_EQ(overlappingMins(25, 55, isMaxInclusive), (std::vector<int>{20, 40}));
        ASSERT_EQ(overlappingMins(55, 95, isMaxInclusive), (std::vector<int>{60, 80}));
        // Bounds in gaps between vectors.
        ASSERT_EQ(overlappingMins(35, 65, isMaxInclusive), (std::vector<int>{40, 60}));
        ASSERT_EQ(overlappingMins(5, 35, isMaxInclusive), (std::vector<int>{0, 20}));
        ASSERT_EQ(overlappingMins(45, 75, isMaxInclusive), (std::vector<int>{40, 60}));
        // Range entirely inside a gap between vectors.
        ASSERT_EQ(overlappingMins(32, 38, isMaxInclusive), (std::vector<int>{}));
        ASSERT_EQ(overlappingMins(72, 78, isMaxInclusive), (std::vector<int>{}));
        // Bounds before the first chunk and past the last one.
        ASSERT_EQ(overlappingMins(-5, 115, isMaxInclusive),
                  (std::vector<int>{0, 20, 40, 60, 80, 100}));
    }

    // The max bound is the min of the first chunk of a vector, which follows a gap.
    ASSERT_EQ(overlappingMins(5, 40, true), (std::vector<int>{0, 20, 40}));
    ASSERT_EQ(overlappingMins(5, 40, false), (std::vector<int>{0, 20}));
    ASSERT_EQ(overlappingMins(30, 40, true), (std::vector<int>{40}));
    ASSERT_EQ(overlappingMins(30, 40, false), (std::vector<int>{}));
}
}  // namespace

}  // namespace mongo
