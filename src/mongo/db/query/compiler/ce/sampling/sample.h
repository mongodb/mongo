// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/bson/bsonobj.h"
#include "mongo/db/query/compiler/ce/sampling/persistent_sample_gen.h"
#include "mongo/db/query/compiler/metadata/index_entry.h"
#include "mongo/util/modules.h"
#include "mongo/util/string_map.h"
#include "mongo/util/time_support.h"

#include <cstddef>
#include <utility>
#include <vector>

#include <boost/optional/optional.hpp>

namespace mongo::ce {

/**
 * A loaded sample: contains the sampled documents plus metadata describing how the sample was
 * obtained, the projected fields, and sample-dependent cached metadata.
 * Read-only after construction, except for memoized fields.
 */
class Sample {
public:
    // Factory for OTF sample
    static Sample makeOnTheFly(std::vector<BSONObj> docs,
                               SamplingTechniqueEnum technique,
                               boost::optional<int> numChunks = boost::none,
                               StringSet topLevelFieldNames = {}) {
        return Sample(std::move(docs),
                      technique,
                      /*isPersisted=*/false,
                      /*createdAt=*/Date_t::now(),
                      /*numPagesInFullSample=*/boost::none,
                      std::move(topLevelFieldNames),
                      numChunks);
    }

    // Factory for persistent sample
    static Sample makePersisted(std::vector<BSONObj> docs,
                                SamplingTechniqueEnum technique,
                                Date_t createdAt,
                                size_t numPagesInFullSample) {
        return Sample(std::move(docs),
                      technique,
                      /*isPersisted=*/true,
                      createdAt,
                      numPagesInFullSample,
                      // Persisted samples include all fields, so we pass an empty set.
                      // See SampleSpec::topLevelSampleFieldNames.
                      /*topLevelFieldNames=*/{});
    }

    const std::vector<BSONObj>& docs() const {
        return _docs;
    }

    const StringSet& topLevelFieldNames() const {
        return _topLevelFieldNames;
    }

    /**
     * Returns the sample docs, filtered for the given index if needed.
     * Does no filtering if indexEntry == nullptr or if the given index is not partial.
     * For partial indices, this caches the list of sample documents belonging in the index.
     * Note that in this case a further call may render the reference
     * returned by a previous call invalid.
     */
    const std::vector<BSONObj>& getSampleForIndex(const IndexEntry* indexEntry) const;

    /**
     * Returns the number of distinct _id values in the full, unfiltered source sample, memoizing
     * it on demand. This is not an index-eligible count and does not affect the membership cache.
     */
    size_t uniqueDocCount() const;

    size_t size() const {
        return _docs.size();
    }

    bool isPersisted() const {
        return _isPersisted;
    }

    /**
     * The technique that actually produced this sample.
     */
    SamplingTechniqueEnum technique() const {
        return _techniqueUsed;
    }

    /**
     * When the sample was collected. For a persisted sample this is when it was originally
     * generated, not when it was read back.
     */
    Date_t createdAt() const {
        return _createdAt;
    }

    /**
     * Number of page documents the persisted sample was reassembled from. Unset for OTF
     * samples.
     */
    const boost::optional<size_t>& numPagesInFullSample() const {
        return _numPagesInFullSample;
    }

    /**
     * Number of chunks a chunk sample was generated with. Unset for samples of other techniques.
     */
    const boost::optional<int>& numChunks() const {
        return _numChunks;
    }

private:
    Sample(std::vector<BSONObj> docs,
           SamplingTechniqueEnum technique,
           bool isPersisted,
           Date_t createdAt,
           boost::optional<size_t> numPagesInFullSample,
           StringSet topLevelFieldNames,
           boost::optional<int> numChunks = boost::none)
        : _docs(std::move(docs)),
          _topLevelFieldNames(std::move(topLevelFieldNames)),
          _techniqueUsed(technique),
          _isPersisted(isPersisted),
          _createdAt(createdAt),
          _numPagesInFullSample(numPagesInFullSample),
          _numChunks(numChunks) {}

    std::vector<BSONObj> _docs;
    StringSet _topLevelFieldNames;
    struct CacheEntry {
        IndexEntry::Identifier index;
        std::vector<BSONObj> docs;
    };
    mutable boost::optional<CacheEntry> _cache;
    // One count shared by all unfiltered NDV estimates, accounting for repeated sampling.
    mutable boost::optional<size_t> _uniqueDocCount;
    SamplingTechniqueEnum _techniqueUsed;
    bool _isPersisted;
    Date_t _createdAt;
    boost::optional<size_t> _numPagesInFullSample;
    boost::optional<int> _numChunks;
};

}  // namespace mongo::ce
