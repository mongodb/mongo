// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/sbe/values/block_interface.h"

#include "mongo/base/compare_numbers.h"

#include <algorithm>
#include <limits>

namespace mongo::sbe::value {

template <class Stream>
Stream& streamInsertionImpl(Stream& s, const DeblockedTagVals& deblocked) {
    for (size_t i = 0; i < deblocked.count(); ++i) {
        s << std::pair(deblocked.tags()[i], deblocked.vals()[i]) << " ";
    }
    return s;
}

std::ostream& operator<<(std::ostream& stream, const DeblockedTagVals& vals) {
    return streamInsertionImpl(stream, vals);
}

str::stream& operator<<(str::stream& stream, const DeblockedTagVals& vals) {
    return streamInsertionImpl(stream, vals);
}

void DeblockedTagValStorage::copyValuesFrom(const DeblockedTagValStorage& other) {
    if (other.owned) {
        owned = true;
        tags.resize(other.tags.size(), value::TypeTags::Nothing);
        vals.resize(other.vals.size(), 0);

        for (size_t i = 0; i < other.tags.size(); ++i) {
            auto [cpyTag, cpyVal] = copyValue(other.tags[i], other.vals[i]);
            tags[i] = cpyTag;
            vals[i] = cpyVal;
        }
    } else {
        owned = false;
        tags = other.tags;
        vals = other.vals;
    }
}

void DeblockedTagValStorage::release() {
    if (owned) {
        owned = false;
        // Only need to release values if we don't know the type or know they aren't shallow.
        if (tag == TypeTags::Nothing || !isShallowType(tag)) {
            for (size_t i = 0; i < tags.size(); ++i) {
                releaseValue(tags[i], vals[i]);
            }
        }
    }
}

DeblockedTagVals Int64RecordIdBlock::deblock(boost::optional<DeblockedTagValStorage>& storage) {
    if (!storage) {
        DeblockedTagValStorage deblocked;
        // The RecordId objects are owned by the _ridStorage vector.
        deblocked.owned = false;
        // We can safely initialize the tags to RecordId since the values are marked as unowned.
        deblocked.tags.resize(_vals.size(), TypeTags::RecordId);
        deblocked.tag = TypeTags::RecordId;
        deblocked.isDense = true;
        deblocked.vals.resize(_vals.size(), 0);
        // Do a single allocation for all of the RecordIds, materializing and pointing to each in
        // the same pass.
        _ridStorage.resize(_vals.size());
        for (size_t i = 0; i < _vals.size(); ++i) {
            _ridStorage[i] = RecordId(_vals[i]);
            deblocked.vals[i] = value::bitcastFrom<RecordId*>(&_ridStorage[i]);
        }
        storage.emplace(std::move(deblocked));
    }

    return {_vals.size(),
            _vals.empty() ? nullptr : storage->tags.data(),
            _vals.empty() ? nullptr : storage->vals.data(),
            TypeTags::RecordId,
            true};
}

int Int64RecordIdBlock::getApproximateSize() const {
    // The RecordIds live in _ridStorage, so account for its backing buffer directly rather than
    // per deblocked value. This keeps the reported size independent of whether the block has been
    // deblocked.
    int result = sizeof(*this) + sizeof(int64_t) * _vals.capacity() +
        sizeof(RecordId) * _ridStorage.capacity();
    if (_deblockedStorage) {
        result += sizeof(TypeTags) * _deblockedStorage->tags.capacity() +
            sizeof(Value) * _deblockedStorage->vals.capacity();
    }
    return result;
}

void StringRecordIdBlock::reset(std::vector<RecordId> vals) {
    dassert(std::ranges::all_of(vals, &RecordId::isStr));
    _deblockedStorage.reset();
    _vals = std::move(vals);
}

DeblockedTagVals StringRecordIdBlock::deblock(boost::optional<DeblockedTagValStorage>& storage) {
    if (!storage) {
        DeblockedTagValStorage deblocked;
        deblocked.tags.resize(_vals.size(), TypeTags::RecordId);
        deblocked.tag = TypeTags::RecordId;
        deblocked.isDense = true;
        deblocked.vals.reserve(_vals.size());
        for (auto& rid : _vals) {
            deblocked.vals.push_back(bitcastFrom<RecordId*>(&rid));
        }
        storage.emplace(std::move(deblocked));
    }

    return {_vals.size(),
            _vals.empty() ? nullptr : storage->tags.data(),
            _vals.empty() ? nullptr : storage->vals.data(),
            TypeTags::RecordId,
            true};
}

int StringRecordIdBlock::getApproximateSize() const {
    size_t result = sizeof(*this) + sizeof(RecordId) * _vals.capacity();
    for (const auto& rid : _vals) {
        // The RecordId itself is already counted in the vector's capacity.
        result += rid.memUsage() - sizeof(RecordId);
    }
    if (_deblockedStorage) {
        result += sizeof(TypeTags) * _deblockedStorage->tags.capacity() +
            sizeof(Value) * _deblockedStorage->vals.capacity();
    }
    return static_cast<int>(std::min<size_t>(result, std::numeric_limits<int>::max()));
}

std::unique_ptr<ValueBlock> ValueBlock::map(const ColumnOp& op) {
    return defaultMapImpl(op);
}

std::unique_ptr<ValueBlock> ValueBlock::mapMonotonicFastPath(const ColumnOp& op) {
    // If the ColumnOp function is monotonic and the block is dense, we can try to map the whole
    // bucket to a MonoBlock instead of mapping each value iteratively.
    if (static_cast<bool>(op.opType.flags & ColumnOpType::kMonotonic) &&
        tryDense().get_value_or(false)) {
        auto [lbTag, lbVal] = tryLowerBound();
        auto [ubTag, ubVal] = tryUpperBound();

        // NaN is an outlier that compares false against everything, so a bound of NaN breaks the
        // monotonicity assumption below. Fall back to processing the whole block in that case.
        if (isNaN(lbTag, lbVal) || isNaN(ubTag, ubVal)) {
            return nullptr;
        }

        if (lbTag == ubTag && lbTag != value::TypeTags::Nothing) {
            auto minOwned = op.processSingle(lbTag, lbVal);
            auto maxOwned = op.processSingle(ubTag, ubVal);

            auto [cmpTag, cmpVal] = value::compareValue(
                minOwned.tag(), minOwned.value(), maxOwned.tag(), maxOwned.value());
            if (cmpTag == value::TypeTags::NumberInt32 && cmpVal == 0) {
                auto [resTag, resVal] = minOwned.releaseToRaw();
                return std::make_unique<MonoBlock>(count(), resTag, resVal);
            }
        }
    }
    // The min and max didn't exist or didn't map to the same value so we need to process the whole
    // block.
    return nullptr;
}

std::unique_ptr<ValueBlock> ValueBlock::defaultMapImpl(const ColumnOp& op) {
    if (auto fastPathResult = this->mapMonotonicFastPath(op); fastPathResult) {
        return fastPathResult;
    }

    auto extracted = extract();

    if (extracted.count() == 0) {
        return std::make_unique<HeterogeneousBlock>();
    }

    std::vector<TypeTags> tags(extracted.count(), TypeTags::Nothing);
    std::vector<Value> vals(extracted.count(), Value{0u});

    ValueVectorGuard blockGuard(tags, vals);
    op.processBatch(
        extracted.tags(), extracted.vals(), tags.data(), vals.data(), extracted.count());
    blockGuard.reset();

    return buildBlockFromStorage(std::move(tags), std::move(vals));
}

std::unique_ptr<ValueBlock> buildBlockFromStorage(std::vector<value::TypeTags> tags,
                                                  std::vector<value::Value> vals) {
    if (vals.empty()) {
        return std::make_unique<HeterogeneousBlock>();
    }

    if ((validHomogeneousType(tags[0]) || tags[0] == TypeTags::Nothing) &&
        std::all_of(tags.begin(), tags.end(), [&](TypeTags tag) { return tag == tags[0]; })) {

        if (std::all_of(
                vals.begin(), vals.end(), [&](value::Value value) { return value == vals[0]; })) {
            // We know that the value is shallow since the tag is validHomogeneousType.
            return std::make_unique<MonoBlock>(vals.size(), tags[0], vals[0]);
        }

        switch (tags[0]) {
            case value::TypeTags::Boolean: {
                return std::make_unique<value::BoolBlock>(std::move(vals));
            }
            case value::TypeTags::NumberInt32: {
                return std::make_unique<value::Int32Block>(std::move(vals));
            }
            case value::TypeTags::NumberInt64: {
                return std::make_unique<value::Int64Block>(std::move(vals));
            }
            case value::TypeTags::NumberDouble: {
                return std::make_unique<value::DoubleBlock>(std::move(vals));
            }
            case value::TypeTags::Date: {
                return std::make_unique<value::DateBlock>(std::move(vals));
            }
            default:
                break;
        }
    }

    return std::make_unique<HeterogeneousBlock>(std::move(tags), std::move(vals));
}

std::unique_ptr<ValueBlock> HeterogeneousBlock::map(const ColumnOp& op) {
    size_t numElems = _vals.size();
    if (numElems == 0) {
        return std::make_unique<HeterogeneousBlock>();
    }

    std::vector<TypeTags> tags(numElems, TypeTags::Nothing);
    std::vector<Value> vals(numElems, Value{0u});

    ValueVectorGuard blockGuard(tags, vals);
    op.processBatch(_tags.data(), _vals.data(), tags.data(), vals.data(), numElems);
    blockGuard.reset();

    return buildBlockFromStorage(std::move(tags), std::move(vals));
}

TokenizedBlock ValueBlock::tokenize() {
    auto extracted = extract();
    std::vector<TypeTags> tokenTags;
    std::vector<Value> tokenVals;
    std::vector<size_t> idxs(extracted.count(), 0);

    size_t uniqueCount = 0;
    auto tokenMap = ValueMapType<size_t>{0, value::ValueHash(), value::ValueEq()};
    for (size_t i = 0; i < extracted.count(); ++i) {
        auto [it, inserted] =
            tokenMap.insert({extracted.tags()[i], extracted.vals()[i]}, uniqueCount);
        if (inserted) {
            uniqueCount++;
            auto [cpyTag, cpyVal] = value::copyValue(extracted.tags()[i], extracted.vals()[i]);
            tokenTags.push_back(cpyTag), tokenVals.push_back(cpyVal);
        }
        idxs[i] = it->second;
    }
    return {std::make_unique<HeterogeneousBlock>(std::move(tokenTags), std::move(tokenVals)), idxs};
}

std::unique_ptr<MonoBlock> MonoBlock::makeNothingBlock(size_t ct) {
    return std::make_unique<value::MonoBlock>(ct, value::TypeTags::Nothing, value::Value{0u});
}

TokenizedBlock MonoBlock::tokenize() {
    std::vector<TypeTags> tokenTags;
    std::vector<Value> tokenVals;

    if (_count > 0) {
        auto [tag, val] = value::copyValue(_tag, _val);
        tokenTags.emplace_back(tag);
        tokenVals.emplace_back(val);
    }

    return {std::make_unique<HeterogeneousBlock>(std::move(tokenTags), std::move(tokenVals)),
            std::vector<size_t>(_count, 0)};
}

namespace {
/**
 * Defines equivalence of two Value's. Should only be used for NumberInt32, NumberInt64, and Date.
 */
template <typename T>
struct IntValueEq {
    explicit IntValueEq() {}

    bool operator()(const Value& lhs, const Value& rhs) const {
        T bcLHS = bitcastTo<T>(lhs);
        T bcRHS = bitcastTo<T>(rhs);

        // flat_hash_map does not use three way comparsion, so this equality comparison is
        // sufficient.
        return bcLHS == bcRHS;
    }
};
}  // namespace

template <typename T, value::TypeTags TypeTag>
std::unique_ptr<ValueBlock> HomogeneousBlock<T, TypeTag>::map(const ColumnOp& op) {
    if (auto fastPathResult = this->mapMonotonicFastPath(op); fastPathResult) {
        return fastPathResult;
    }

    size_t blockSize = _presentBitset.size();
    if (blockSize == 0) {
        // The block is empty.
        return std::make_unique<HeterogeneousBlock>();
    }

    size_t numVals = _vals.size();
    if (numVals == 0) {
        // The block has only Nothing values.
        return std::make_unique<value::MonoBlock>(blockSize,
                                                  op.processSingle(value::TypeTags::Nothing, 0));
    }

    std::vector<TypeTags> tags(numVals, TypeTags::Nothing);
    std::vector<Value> vals(numVals, Value{0u});

    ValueVectorGuard blockGuard(tags, vals);
    // Fast path for dense case, everything can be processed in one chunk.
    op.processBatch(TypeTag, _vals.data(), tags.data(), vals.data(), numVals);

    if (numVals == blockSize) {
        // The block is dense.
        blockGuard.reset();
        return buildBlockFromStorage(std::move(tags), std::move(vals));
    }

    // If the block is not dense, we have to get the result for Nothing input(s).
    auto nullOwned = op.processSingle(value::TypeTags::Nothing, 0);

    // Then, insert it in the proper places.
    std::vector<TypeTags> mergedTags(blockSize, TypeTags::Nothing);
    std::vector<Value> mergedVals(blockSize, Value{0u});

    size_t valIdx = 0;
    for (size_t i = 0; i < blockSize; ++i) {
        if (_presentBitset[i]) {
            mergedTags[i] = tags[valIdx];
            mergedVals[i] = vals[valIdx];
            valIdx++;
        } else {
            std::tie(mergedTags[i], mergedVals[i]) = nullOwned.copy().releaseToRaw();
        }
    }
    blockGuard.reset();
    return buildBlockFromStorage(std::move(mergedTags), std::move(mergedVals));
}

template std::unique_ptr<ValueBlock> BoolBlock::map(const ColumnOp& op);
template std::unique_ptr<ValueBlock> Int32Block::map(const ColumnOp& op);
template std::unique_ptr<ValueBlock> Int64Block::map(const ColumnOp& op);
template std::unique_ptr<ValueBlock> DateBlock::map(const ColumnOp& op);
template std::unique_ptr<ValueBlock> DoubleBlock::map(const ColumnOp& op);


// Should not be used for DoubleBlocks since hashValue has special handling of NaN's that differs
// from naively using absl::Hash<double>.
template <typename T, value::TypeTags TypeTag>
TokenizedBlock HomogeneousBlock<T, TypeTag>::tokenize() {
    std::vector<Value> tokenVals{};
    std::vector<size_t> idxs(_presentBitset.size(), 0);

    auto tokenMap = absl::flat_hash_map<Value, size_t, absl::Hash<T>, IntValueEq<T>>{};

    bool isDense = *tryDense();
    size_t uniqueCount = 0;
    if (!isDense) {
        tokenVals.push_back(Value{0u});
        ++uniqueCount;
    }

    // We make Nothing the first token and initialize 'idxs' to all zeroes. This means that Nothing
    // is our "default" value, and we only have to set values in idxes for non-Nothings.
    size_t bitsetIndex = _presentBitset.find_first();
    for (size_t i = 0; i < _vals.size() && bitsetIndex < _presentBitset.size(); ++i) {
        auto [it, inserted] = tokenMap.insert({_vals[i], uniqueCount});
        if (inserted) {
            ++uniqueCount;
            tokenVals.push_back(_vals[i]);
        }
        idxs[bitsetIndex] = it->second;
        bitsetIndex = _presentBitset.find_next(bitsetIndex);
    }

    std::vector<TypeTags> tokenTags(uniqueCount, TypeTag);
    if (!isDense) {
        // First token is always Nothing for non-dense blocks.
        tokenTags[0] = TypeTags::Nothing;
    }
    return {std::make_unique<HeterogeneousBlock>(std::move(tokenTags), std::move(tokenVals)), idxs};
}

template TokenizedBlock Int32Block::tokenize();
template TokenizedBlock Int64Block::tokenize();
template TokenizedBlock DateBlock::tokenize();

template <>
TokenizedBlock DoubleBlock::tokenize() {
    return ValueBlock::tokenize();
}

template <>
TokenizedBlock BoolBlock::tokenize() {
    return ValueBlock::tokenize();
}

std::unique_ptr<ValueBlock> ValueBlock::fillEmpty(TypeTags fillTag, Value fillVal) {
    if (tryDense().get_value_or(false)) {
        return nullptr;
    }

    auto deblocked = extract();
    std::vector<TypeTags> tags(deblocked.count());
    std::vector<Value> vals(deblocked.count());
    for (size_t i = 0; i < deblocked.count(); ++i) {
        if (deblocked.tags()[i] == value::TypeTags::Nothing) {
            auto [tag, val] = value::copyValue(fillTag, fillVal);
            tags[i] = tag;
            vals[i] = val;
        } else {
            auto [tag, val] = value::copyValue(deblocked.tags()[i], deblocked.vals()[i]);
            tags[i] = tag;
            vals[i] = val;
        }
    }

    return std::make_unique<HeterogeneousBlock>(std::move(tags), std::move(vals));
}

template <typename T, value::TypeTags TypeTag>
std::unique_ptr<ValueBlock> HomogeneousBlock<T, TypeTag>::fillEmpty(TypeTags fillTag,
                                                                    Value fillVal) {
    if (*tryDense()) {
        return nullptr;
    } else if (fillTag == TypeTag) {
        // If _vals.size() is 0, then we know all values in the block (if there are any to begin
        // with) must be Nothings. We also know that fillTag must be shallow since HomogeneousBlocks
        // can only store shallow types.
        if (_vals.size() == 0) {
            return std::make_unique<MonoBlock>(_presentBitset.size(), fillTag, fillVal);
        }
        size_t valsIndex = 0;
        std::vector<Value> vals(_presentBitset.size());
        for (size_t i = 0; i < _presentBitset.size(); ++i) {
            if (_presentBitset[i]) {
                vals[i] = _vals[valsIndex++];
            } else {
                vals[i] = fillVal;
            }
        }
        return std::make_unique<HomogeneousBlock<T, TypeTag>>(std::move(vals));
    }
    return ValueBlock::fillEmpty(fillTag, fillVal);
}

template std::unique_ptr<ValueBlock> Int32Block::fillEmpty(TypeTags fillTag, Value fillVal);
template std::unique_ptr<ValueBlock> Int64Block::fillEmpty(TypeTags fillTag, Value fillVal);
template std::unique_ptr<ValueBlock> DateBlock::fillEmpty(TypeTags fillTag, Value fillVal);
template std::unique_ptr<ValueBlock> DoubleBlock::fillEmpty(TypeTags fillTag, Value fillVal);
template std::unique_ptr<ValueBlock> BoolBlock::fillEmpty(TypeTags fillTag, Value fillVal);

std::unique_ptr<ValueBlock> ValueBlock::fillType(uint32_t typeMask,
                                                 TypeTags fillTag,
                                                 Value fillVal) {
    auto deblocked = extract();
    std::vector<TypeTags> tags(deblocked.count());
    std::vector<Value> vals(deblocked.count());
    for (size_t i = 0; i < deblocked.count(); ++i) {
        // For Nothing values, we will always take the else branch.
        if (static_cast<bool>(getBSONTypeMask(deblocked.tags()[i]) & typeMask)) {
            auto [tag, val] = value::copyValue(fillTag, fillVal);
            tags[i] = tag;
            vals[i] = val;
        } else {
            auto [tag, val] = value::copyValue(deblocked.tags()[i], deblocked.vals()[i]);
            tags[i] = tag;
            vals[i] = val;
        }
    }

    return std::make_unique<HeterogeneousBlock>(std::move(tags), std::move(vals));
}

std::unique_ptr<ValueBlock> MonoBlock::fillType(uint32_t typeMask,
                                                TypeTags fillTag,
                                                Value fillVal) {
    if (static_cast<bool>(getBSONTypeMask(_tag) & typeMask)) {
        auto [tag, val] = copyValue(fillTag, fillVal);
        return std::make_unique<MonoBlock>(_count, tag, val);
    }
    return nullptr;
}

template <typename T, value::TypeTags TypeTag>
std::unique_ptr<ValueBlock> HomogeneousBlock<T, TypeTag>::fillType(uint32_t typeMask,
                                                                   TypeTags fillTag,
                                                                   Value fillVal) {
    if (static_cast<bool>(getBSONTypeMask(TypeTag) & typeMask)) {
        // We know that fillTag must be shallow since HomogeneousBlocks can only store
        // shallow types.
        if (*tryDense() || fillTag == value::TypeTags::Nothing) {
            return std::make_unique<MonoBlock>(count(), fillTag, fillVal);
        } else if (fillTag == TypeTag) {
            std::vector<Value> vals(_vals.size(), fillVal);
            return std::make_unique<HomogeneousBlock<T, TypeTag>>(std::move(vals), _presentBitset);
        } else {
            return ValueBlock::fillType(typeMask, fillTag, fillVal);
        }
    }
    return nullptr;
}

template std::unique_ptr<ValueBlock> Int32Block::fillType(uint32_t typeMask,
                                                          TypeTags fillTag,
                                                          Value fillVal);
template std::unique_ptr<ValueBlock> Int64Block::fillType(uint32_t typeMask,
                                                          TypeTags fillTag,
                                                          Value fillVal);
template std::unique_ptr<ValueBlock> DateBlock::fillType(uint32_t typeMask,
                                                         TypeTags fillTag,
                                                         Value fillVal);
template std::unique_ptr<ValueBlock> DoubleBlock::fillType(uint32_t typeMask,
                                                           TypeTags fillTag,
                                                           Value fillVal);
template std::unique_ptr<ValueBlock> BoolBlock::fillType(uint32_t typeMask,
                                                         TypeTags fillTag,
                                                         Value fillVal);

std::unique_ptr<ValueBlock> ValueBlock::exists() {
    if (tryDense().get_value_or(false)) {
        return std::make_unique<MonoBlock>(
            count(), TypeTags::Boolean, value::bitcastFrom<bool>(true));
    }
    auto extracted = extract();
    std::vector<Value> vals(extracted.count());
    for (size_t i = 0; i < extracted.count(); ++i) {
        vals[i] = value::bitcastFrom<bool>(extracted.tags()[i] != TypeTags::Nothing);
    }
    return std::make_unique<BoolBlock>(std::move(vals));
}

template <typename T, class Cmp>
size_t cmpImpl(value::Value lhs, value::Value rhs, size_t lhsIdx, size_t rhsIdx, const Cmp& cmp) {
    if constexpr (std::is_same_v<T, double>) {
        // Capture MQL double comparison semantics.
        return cmp(compareDoubles(value::bitcastTo<T>(lhs), value::bitcastTo<T>(rhs)), 0) ? lhsIdx
                                                                                          : rhsIdx;
    } else {
        return cmp(value::bitcastTo<T>(lhs), value::bitcastTo<T>(rhs)) ? lhsIdx : rhsIdx;
    }
}

template <typename T, value::TypeTags TypeTag>
template <typename Cmp>
boost::optional<size_t> HomogeneousBlock<T, TypeTag>::argMinMaxImpl(Cmp cmp) {
    size_t bestIdx = 0;
    if (_vals.empty()) {
        return boost::none;
    } else if (*tryDense()) {
        for (size_t i = bestIdx; i < _vals.size(); ++i) {
            bestIdx = cmpImpl<T>(_vals[i], _vals[bestIdx], i, bestIdx, cmp);
        }
    } else {
        // This is currently only used for sort keys which should never have Nothings so we will
        // just return boost::none if the block is not dense.
        return boost::none;
    }
    return bestIdx;
}

template <typename T, TypeTags TypeTag>
boost::optional<size_t> HomogeneousBlock<T, TypeTag>::argMin() {
    return argMinMaxImpl<std::less<>>();
}

template boost::optional<size_t> Int32Block::argMin();
template boost::optional<size_t> Int64Block::argMin();
template boost::optional<size_t> DateBlock::argMin();
template boost::optional<size_t> DoubleBlock::argMin();
template boost::optional<size_t> BoolBlock::argMin();

template <typename T, TypeTags TypeTag>
boost::optional<size_t> HomogeneousBlock<T, TypeTag>::argMax() {
    return argMinMaxImpl<std::greater<>>();
}

template boost::optional<size_t> Int32Block::argMax();
template boost::optional<size_t> Int64Block::argMax();
template boost::optional<size_t> DateBlock::argMax();
template boost::optional<size_t> DoubleBlock::argMax();
template boost::optional<size_t> BoolBlock::argMax();

value::TagValueView ValueBlock::at(size_t idx) {
    auto deblocked = extract();
    tassert(11089619, "Out of bounds read in ValueBlock", idx < deblocked.count());
    return deblocked[idx];
}

template <typename T, value::TypeTags TypeTag>
value::TagValueView HomogeneousBlock<T, TypeTag>::at(size_t idx) {
    tassert(11089618, "Out of bounds read in HomogeneousBlock", idx < count());
    // Avoid extracting if possible.
    if (*tryDense()) {
        return {TypeTag, _vals[idx]};
    }
    return ValueBlock::at(idx);
}

template value::TagValueView Int32Block::at(size_t idx);
template value::TagValueView Int64Block::at(size_t idx);
template value::TagValueView DateBlock::at(size_t idx);
template value::TagValueView DoubleBlock::at(size_t idx);
template value::TagValueView BoolBlock::at(size_t idx);

void HeterogeneousBlock::push_back(TypeTags t, Value v) {
    TagValueOwned owned = TagValueOwned::fromRaw(t, v);

    _vals.push_back(v);
    _tags.push_back(t);

    owned.disown();
}
}  // namespace mongo::sbe::value
