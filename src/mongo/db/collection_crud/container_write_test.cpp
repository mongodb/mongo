// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/collection_crud/container_write.h"

#include "mongo/db/op_observer/op_observer_impl.h"
#include "mongo/db/op_observer/op_observer_registry.h"
#include "mongo/db/op_observer/operation_logger_impl.h"
#include "mongo/db/repl/container_oplog_entry_gen.h"
#include "mongo/db/repl/oplog_entry.h"
#include "mongo/db/repl/oplog_interface_local.h"
#include "mongo/db/repl/replication_coordinator.h"
#include "mongo/db/rss/replicated_storage_service.h"
#include "mongo/db/shard_role/lock_manager/lock_manager_defs.h"
#include "mongo/db/shard_role/shard_catalog/catalog_raii.h"
#include "mongo/db/shard_role/shard_catalog/catalog_test_fixture.h"
#include "mongo/db/storage/container_base.h"
#include "mongo/db/storage/ident.h"
#include "mongo/db/storage/stub_container.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"

#include <limits>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace mongo {
namespace {

using namespace std::string_view_literals;

std::span<const char> span(const std::string& s) {
    return std::span<const char>{s.data(), s.size()};
}

std::string_view view(std::span<const char> s) {
    return std::string_view{s.data(), s.size()};
}

std::vector<std::span<const char>> spans(const std::vector<std::string>& strings) {
    std::vector<std::span<const char>> out;
    out.reserve(strings.size());
    for (const auto& s : strings) {
        out.push_back(span(s));
    }
    return out;
}

constexpr auto kIdent = "internal-containerWriteTest"sv;

enum class KeyKind { kInteger, kString };

/**
 * Container whose inserts always fail, to exercise the path where the storage write is rejected and
 * therefore nothing may be logged.
 */
class RejectingIntegerKeyedContainer final : public IntegerKeyedContainerBase {
public:
    RejectingIntegerKeyedContainer() : IntegerKeyedContainerBase(nullptr) {}
    using IntegerKeyedContainerBase::insert;
    Status insert(RecoveryUnit&,
                  int64_t,
                  std::span<const char>,
                  container::ExistingKeyPolicy) final {
        return {ErrorCodes::OperationFailed, "rejected"};
    }
    Status update(RecoveryUnit&, int64_t, std::span<const char>) final {
        return Status::OK();
    }
    Status remove(RecoveryUnit&, int64_t) final {
        return Status::OK();
    }
    std::unique_ptr<Cursor> getCursor(RecoveryUnit&) const final {
        return nullptr;
    }
};

class RejectingStringKeyedContainer final : public StringKeyedContainerBase {
public:
    RejectingStringKeyedContainer() : StringKeyedContainerBase(nullptr) {}
    using StringKeyedContainerBase::insert;
    Status insert(RecoveryUnit&,
                  std::span<const char>,
                  std::span<const char>,
                  container::ExistingKeyPolicy) final {
        return {ErrorCodes::OperationFailed, "rejected"};
    }
    Status update(RecoveryUnit&, std::span<const char>, std::span<const char>) final {
        return Status::OK();
    }
    Status remove(RecoveryUnit&, std::span<const char>) final {
        return Status::OK();
    }
    std::unique_ptr<Cursor> getCursor(RecoveryUnit&) const final {
        return nullptr;
    }
};

class ContainerWriteTest : public CatalogTestFixture {
public:
    void setUp() override {
        CatalogTestFixture::setUp();

        auto registry = std::make_unique<OpObserverRegistry>();
        registry->addObserver(
            std::make_unique<OpObserverImpl>(std::make_unique<OperationLoggerImpl>()));
        getServiceContext()->resetOpObserver_forTest(std::move(registry));

        _integerContainer.setIdent(std::make_shared<Ident>(kIdent));
        _stringContainer.setIdent(std::make_shared<Ident>(kIdent));
    }

    IntegerKeyedContainer& integerContainer() {
        return _integerContainer;
    }

    StringKeyedContainer& stringContainer() {
        return _stringContainer;
    }

    RecoveryUnit& recoveryUnit() {
        return *shard_role_details::getRecoveryUnit(operationContext());
    }

    /**
     * Returns the container insert entries currently in the oplog, in the order they were written,
     * asserting that there are exactly 'numExpected' of them (if given). The returned 'o' objects
     * are parsed through the container oplog entry IDL, so a malformed entry fails here.
     *
     * Each entry must also be well formed for a container of the given 'kind':
     *  - 'o' holds only the key and, optionally, the value field (the IDL struct is non-strict, so
     * unknown fields would otherwise go unnoticed) and there is no 'o2'.
     *  - Integer-keyed entries have an int key and a non-empty array of values.
     *  - String-keyed entries have a non-empty array of keys and either one non-empty bytes value
     *    or no value at all (empty values are omitted).
     *  - Optimes strictly increase.
     *
     * The BSONObjs backing the parsed views are kept alive in 'entries'.
     */
    std::vector<repl::ContainerInsertOplogEntryO> getNContainerInsertEntries(
        std::optional<int> numExpected, KeyKind kind, std::vector<BSONObj>& entries) {
        repl::OplogInterfaceLocal oplogInterface(operationContext());
        auto iter = oplogInterface.makeIterator();
        std::vector<BSONObj> reversed;
        while (true) {
            auto swEntry = iter->next();
            if (swEntry.getStatus() == ErrorCodes::CollectionIsEmpty) {
                break;
            }
            reversed.push_back(swEntry.getValue().first.getOwned());
        }
        // The oplog iterator returns entries newest-first.
        entries.assign(reversed.rbegin(), reversed.rend());

        std::vector<repl::ContainerInsertOplogEntryO> parsed;
        repl::OpTime previousOpTime;
        for (const auto& entry : entries) {
            const auto oplogEntry = unittest::assertGet(repl::OplogEntry::parse(entry));
            ASSERT_EQ(oplogEntry.getOpType(), repl::OpTypeEnum::kContainerInsert) << entry;
            ASSERT_EQ(oplogEntry.getEntry().getContainer(), kIdent) << entry;
            ASSERT_FALSE(oplogEntry.getObject2()) << entry;
            ASSERT_TRUE(previousOpTime < oplogEntry.getOpTime()) << entry;
            previousOpTime = oplogEntry.getOpTime();

            for (const auto& field : oplogEntry.getObject()) {
                ASSERT_TRUE(field.fieldNameStringData() ==
                                repl::ContainerInsertOplogEntryO::kKeyFieldName ||
                            field.fieldNameStringData() ==
                                repl::ContainerInsertOplogEntryO::kValueFieldName)
                    << entry;
            }
            parsed.push_back(repl::ContainerInsertOplogEntryO::parse(
                oplogEntry.getObject(), IDLParserContext("ContainerInsertOplogEntryO")));
            assertWellFormed(parsed.back(), kind, entry);
        }
        BSONArrayBuilder bab;
        for (const auto& entry : entries) {
            bab.append(entry);
        }
        if (numExpected) {
            ASSERT_EQ(parsed.size(), static_cast<size_t>(*numExpected)) << bab.arr();
        }
        return parsed;
    }

    /**
     * Asserts that the oplog holds 'numExpected' well-formed integer-keyed insert entries which,
     * expanded back into (key, value) pairs, are exactly 'keys' and 'values' in order.
     *
     * Each entry stores a start key K and an array of N values rather than N separate keys: the
     * i-th value belongs to key K+i. For example, start key 10 with values [a, b, c] stands for
     * (10, a), (11, b), (12, c). A single entry can therefore cover several consecutive inserts,
     * so 'numExpected' counts oplog entries, not individual (key, value) pairs.
     */
    std::vector<repl::ContainerInsertOplogEntryO> assertIntegerInserts(
        int numExpected, const std::vector<int64_t>& keys, const std::vector<std::string>& values) {
        std::vector<BSONObj> raw;
        auto entries = getNContainerInsertEntries(numExpected, KeyKind::kInteger, raw);

        size_t next = 0;
        for (const auto& entry : entries) {
            const auto& vals = entry.getValue()->getArrayVal();
            for (size_t i = 0; i < vals.size(); ++i, ++next) {
                ASSERT_LT(next, keys.size());
                ASSERT_EQ(entry.getKey().getIntKey() + static_cast<int64_t>(i), keys[next]);
                ASSERT_EQ(view(vals[i]), values[next]);
            }
        }
        ASSERT_EQ(next, keys.size());
        return entries;
    }

    /**
     * Asserts that the oplog holds 'numExpected' well-formed string-keyed insert entries which,
     * expanded back into (key, value) pairs, are exactly 'keys' and 'values' in order. An entry
     * with no value stands for an empty value.
     */
    std::vector<repl::ContainerInsertOplogEntryO> assertStringInserts(
        int numExpected,
        const std::vector<std::string>& keys,
        const std::vector<std::string>& values) {
        std::vector<BSONObj> raw;
        auto entries = getNContainerInsertEntries(numExpected, KeyKind::kString, raw);

        size_t next = 0;
        for (const auto& entry : entries) {
            const std::string_view value =
                entry.getValue() ? view(entry.getValue()->data()) : std::string_view{};
            for (const auto& key : entry.getKey().getBytesArrayKey()) {
                ASSERT_LT(next, keys.size());
                ASSERT_EQ(view(key), keys[next]);
                ASSERT_EQ(value, values[next]);
                ++next;
            }
        }
        ASSERT_EQ(next, keys.size());
        return entries;
    }

private:
    static void assertWellFormed(const repl::ContainerInsertOplogEntryO& o,
                                 KeyKind kind,
                                 const BSONObj& entry) {
        switch (kind) {
            case KeyKind::kInteger:
                ASSERT_TRUE(o.getKey().isIntKey()) << entry;
                ASSERT_TRUE(o.getValue().has_value()) << entry;
                ASSERT_TRUE(o.getValue()->isArrayVal()) << entry;
                ASSERT_FALSE(o.getValue()->getArrayVal().empty()) << entry;
                break;
            case KeyKind::kString:
                ASSERT_TRUE(o.getKey().isArrayKey()) << entry;
                ASSERT_NE(o.getKey().getArrayKeySize(), 0u) << entry;
                if (o.getValue()) {
                    ASSERT_TRUE(o.getValue()->isBytesVal()) << entry;
                    ASSERT_FALSE(o.getValue()->data().empty()) << entry;
                }
                break;
        }
    }

    unittest::ServerParameterGuard _containerWrites{"featureFlagContainerWrites", true};
    unittest::ServerParameterGuard _batchedContainerWrites{"featureFlagBatchedContainerWrites",
                                                           true};

    StubIntegerKeyedContainer _integerContainer;
    StubStringKeyedContainer _stringContainer;
};

// An integer-keyed batch whose keys form one contiguous run collapses into a single oplog entry
// carrying the first key and the array of values.
TEST_F(ContainerWriteTest, IntegerKeyedBatchWithContiguousKeysEmitsSingleOplogEntry) {
    Lock::GlobalLock lock{operationContext(), MODE_IX};

    const std::vector<int64_t> keys{100, 101, 102};
    const std::vector<std::string> values{"a", "bb", "ccc"};
    const auto valueSpans = spans(values);

    ASSERT_OK(container_write::insert(
        operationContext(), recoveryUnit(), integerContainer(), keys, valueSpans));

    const auto entries = assertIntegerInserts(1, keys, values);
    ASSERT_EQ(entries[0].getKey().getIntKey(), 100);
}

// A string-keyed batch whose entries all share one value collapses into a single oplog entry
// carrying the array of keys and the shared value.
TEST_F(ContainerWriteTest, StringKeyedBatchWithIdenticalValuesEmitsSingleOplogEntry) {
    Lock::GlobalLock lock{operationContext(), MODE_IX};

    const std::vector<std::string> keys{"k0", "k1", "k2"};
    const std::string sharedValue = "shared";
    const std::vector<std::string> values(keys.size(), sharedValue);
    const auto keySpans = spans(keys);
    const auto valueSpans = spans(values);

    ASSERT_OK(container_write::insert(
        operationContext(), recoveryUnit(), stringContainer(), keySpans, valueSpans));

    const auto entries = assertStringInserts(1, keys, values);
    ASSERT_TRUE(entries[0].getValue().has_value());
}

// Empty values are omitted from the entry entirely, which is the shape index-side containers write.
TEST_F(ContainerWriteTest, StringKeyedBatchWithEmptyValuesOmitsValueField) {
    Lock::GlobalLock lock{operationContext(), MODE_IX};

    const std::vector<std::string> keys{"k0", "k1", "k2"};
    const std::vector<std::string> values(keys.size(), "");
    const auto keySpans = spans(keys);
    const auto valueSpans = spans(values);

    ASSERT_OK(container_write::insert(
        operationContext(), recoveryUnit(), stringContainer(), keySpans, valueSpans));

    const auto entries = assertStringInserts(1, keys, values);
    ASSERT_FALSE(entries[0].getValue().has_value());
}

// A gap in the key sequence cannot be expressed by the (first key, value array) format, so the
// batch must be split at the gap.
TEST_F(ContainerWriteTest, IntegerKeyedBatchWithKeyGapEmitsOneOplogEntryPerRun) {
    Lock::GlobalLock lock{operationContext(), MODE_IX};

    const std::vector<int64_t> keys{100, 101, 200, 201, 202};
    const std::vector<std::string> values{"a", "b", "c", "d", "e"};
    const auto valueSpans = spans(values);

    ASSERT_OK(container_write::insert(
        operationContext(), recoveryUnit(), integerContainer(), keys, valueSpans));

    const auto entries = assertIntegerInserts(2, keys, values);
    ASSERT_EQ(entries[0].getKey().getIntKey(), 100);
    ASSERT_EQ(entries[0].getValue()->getArrayVal().size(), 2u);
    ASSERT_EQ(entries[1].getKey().getIntKey(), 200);
    ASSERT_EQ(entries[1].getValue()->getArrayVal().size(), 3u);
}

// A gap immediately before the last key still has to split; the trailing key is its own run.
TEST_F(ContainerWriteTest, IntegerKeyedBatchWithKeyGapBeforeLastKeyEmitsOneOplogEntryPerRun) {
    Lock::GlobalLock lock{operationContext(), MODE_IX};

    const std::vector<int64_t> keys{100, 101, 200};
    const std::vector<std::string> values{"a", "b", "c"};
    const auto valueSpans = spans(values);

    ASSERT_OK(container_write::insert(
        operationContext(), recoveryUnit(), integerContainer(), keys, valueSpans));

    const auto entries = assertIntegerInserts(2, keys, values);
    ASSERT_EQ(entries[0].getKey().getIntKey(), 100);
    ASSERT_EQ(entries[0].getValue()->getArrayVal().size(), 2u);
    ASSERT_EQ(entries[1].getKey().getIntKey(), 200);
    ASSERT_EQ(entries[1].getValue()->getArrayVal().size(), 1u);
}

// Non-contiguous keys throughout degenerate to one oplog entry per key.
TEST_F(ContainerWriteTest, IntegerKeyedBatchWithNoContiguousKeysEmitsOneOplogEntryPerKey) {
    Lock::GlobalLock lock{operationContext(), MODE_IX};

    const std::vector<int64_t> keys{10, 20, 30};
    const std::vector<std::string> values{"a", "b", "c"};
    const auto valueSpans = spans(values);

    ASSERT_OK(container_write::insert(
        operationContext(), recoveryUnit(), integerContainer(), keys, valueSpans));

    const auto entries = assertIntegerInserts(3, keys, values);
    for (const auto& entry : entries) {
        ASSERT_EQ(entry.getValue()->getArrayVal().size(), 1u);
    }
}

// INT64_MAX + 1 overflows, and wrapping around to INT64_MIN would make the two keys look
// contiguous. They are not, so the batch must be split between them.
TEST_F(ContainerWriteTest, IntegerKeyedBatchWrappingFromMaxToMinEmitsOneOplogEntryPerRun) {
    Lock::GlobalLock lock{operationContext(), MODE_IX};

    const std::vector<int64_t> keys{std::numeric_limits<int64_t>::max() - 1,
                                    std::numeric_limits<int64_t>::max(),
                                    std::numeric_limits<int64_t>::min(),
                                    std::numeric_limits<int64_t>::min() + 1};
    const std::vector<std::string> values{"a", "b", "c", "d"};
    const auto valueSpans = spans(values);

    ASSERT_OK(container_write::insert(
        operationContext(), recoveryUnit(), integerContainer(), keys, valueSpans));

    const auto entries = assertIntegerInserts(2, keys, values);
    ASSERT_EQ(entries[0].getKey().getIntKey(), std::numeric_limits<int64_t>::max() - 1);
    ASSERT_EQ(entries[0].getValue()->getArrayVal().size(), 2u);
    ASSERT_EQ(entries[1].getKey().getIntKey(), std::numeric_limits<int64_t>::min());
    ASSERT_EQ(entries[1].getValue()->getArrayVal().size(), 2u);
}

// The (key array, single value) format can only describe keys that share a value, so a change of
// value must split the batch.
TEST_F(ContainerWriteTest, StringKeyedBatchWithDifferingValuesEmitsOneOplogEntryPerRun) {
    Lock::GlobalLock lock{operationContext(), MODE_IX};

    const std::vector<std::string> keys{"k0", "k1", "k2", "k3"};
    const std::vector<std::string> values{"v1", "v1", "v2", "v2"};
    const auto keySpans = spans(keys);
    const auto valueSpans = spans(values);

    ASSERT_OK(container_write::insert(
        operationContext(), recoveryUnit(), stringContainer(), keySpans, valueSpans));

    const auto entries = assertStringInserts(2, keys, values);
    ASSERT_EQ(entries[0].getKey().getArrayKeySize(), 2u);
    ASSERT_EQ(entries[1].getKey().getArrayKeySize(), 2u);
}

// A value change on the last element still has to split; the trailing key is its own run.
TEST_F(ContainerWriteTest, StringKeyedBatchWithDifferingLastValueEmitsOneOplogEntryPerRun) {
    Lock::GlobalLock lock{operationContext(), MODE_IX};

    const std::vector<std::string> keys{"k0", "k1", "k2"};
    const std::vector<std::string> values{"v1", "v1", "v2"};
    const auto keySpans = spans(keys);
    const auto valueSpans = spans(values);

    ASSERT_OK(container_write::insert(
        operationContext(), recoveryUnit(), stringContainer(), keySpans, valueSpans));

    const auto entries = assertStringInserts(2, keys, values);
    ASSERT_EQ(entries[0].getKey().getArrayKeySize(), 2u);
    ASSERT_EQ(entries[1].getKey().getArrayKeySize(), 1u);
}

// A single-element batch takes the same array-shaped path and produces exactly one entry.
TEST_F(ContainerWriteTest, SingleElementBatchesEmitOneOplogEntry) {
    Lock::GlobalLock lock{operationContext(), MODE_IX};

    const std::vector<int64_t> intKeys{7};
    const std::vector<std::string> values{"only"};
    const auto valueSpans = spans(values);

    ASSERT_OK(container_write::insert(
        operationContext(), recoveryUnit(), integerContainer(), intKeys, valueSpans));

    const auto entries = assertIntegerInserts(1, intKeys, values);
    ASSERT_EQ(entries[0].getKey().getIntKey(), 7);
    ASSERT_EQ(entries[0].getValue()->getArrayVal().size(), 1u);
}

// An empty batch is a no-op: nothing is written and nothing is logged.
TEST_F(ContainerWriteTest, EmptyBatchesEmitNoOplogEntries) {
    Lock::GlobalLock lock{operationContext(), MODE_IX};

    ASSERT_OK(container_write::insert(operationContext(),
                                      recoveryUnit(),
                                      integerContainer(),
                                      std::span<const int64_t>{},
                                      std::span<const std::span<const char>>{}));
    ASSERT_OK(container_write::insert(operationContext(),
                                      recoveryUnit(),
                                      stringContainer(),
                                      std::span<const std::span<const char>>{},
                                      std::span<const std::span<const char>>{}));

    std::vector<BSONObj> raw;
    getNContainerInsertEntries(0, KeyKind::kInteger, raw);
}

// Keys and values are matched up by position, so differing lengths are a caller bug that must be
// rejected before anything is written or logged.
TEST_F(ContainerWriteTest, BatchWithMismatchedKeyAndValueCountsIsRejected) {
    Lock::GlobalLock lock{operationContext(), MODE_IX};

    const std::vector<int64_t> twoIntKeys{1, 2};
    const std::vector<int64_t> oneIntKey{1};
    const std::vector<int64_t> noIntKeys;
    const std::vector<std::string> twoStringKeys{"k0", "k1"};
    const std::vector<std::string> oneStringKey{"k0"};
    const std::vector<std::string> noStringKeys;
    const std::vector<std::string> oneValue{"only"};
    const std::vector<std::string> twoValues{"v0", "v1"};
    const std::vector<std::string> noValues;

    const auto twoStringKeySpans = spans(twoStringKeys);
    const auto oneStringKeySpans = spans(oneStringKey);
    const auto noStringKeySpans = spans(noStringKeys);
    const auto oneValueSpans = spans(oneValue);
    const auto twoValueSpans = spans(twoValues);
    const auto noValueSpans = spans(noValues);

    auto assertIntRejected = [&](std::span<const int64_t> keys,
                                 std::span<const std::span<const char>> vals) {
        ASSERT_THROWS_CODE(container_write::insert(
                               operationContext(), recoveryUnit(), integerContainer(), keys, vals),
                           DBException,
                           13274502);
    };
    auto assertStringRejected = [&](std::span<const std::span<const char>> keys,
                                    std::span<const std::span<const char>> vals) {
        ASSERT_THROWS_CODE(container_write::insert(
                               operationContext(), recoveryUnit(), stringContainer(), keys, vals),
                           DBException,
                           13274503);
    };

    // More keys than values.
    assertIntRejected(twoIntKeys, oneValueSpans);
    assertStringRejected(twoStringKeySpans, oneValueSpans);

    // More values than keys.
    assertIntRejected(oneIntKey, twoValueSpans);
    assertStringRejected(oneStringKeySpans, twoValueSpans);

    // Only one side is empty: the empty-batch early exit must not swallow these.
    assertIntRejected(twoIntKeys, noValueSpans);
    assertStringRejected(twoStringKeySpans, noValueSpans);
    assertIntRejected(noIntKeys, oneValueSpans);
    assertStringRejected(noStringKeySpans, oneValueSpans);

    std::vector<BSONObj> raw;
    getNContainerInsertEntries(0, KeyKind::kInteger, raw);
}

// If the container rejects the write (e.g. a duplicate key), the oplog must not record it.
TEST_F(ContainerWriteTest, RejectedInsertsEmitNoOplogEntries) {
    Lock::GlobalLock lock{operationContext(), MODE_IX};

    RejectingIntegerKeyedContainer intContainer;
    intContainer.setIdent(std::make_shared<Ident>(kIdent));
    RejectingStringKeyedContainer strContainer;
    strContainer.setIdent(std::make_shared<Ident>(kIdent));

    const std::string value = "v";
    const std::vector<int64_t> intKeys{1, 2};
    const std::vector<std::string> stringKeys{"k0", "k1"};
    const std::vector<std::string> values{value, value};
    const auto valueSpans = spans(values);
    const auto stringKeySpans = spans(stringKeys);

    ASSERT_EQ(
        container_write::insert(operationContext(), recoveryUnit(), intContainer, 1, span(value))
            .code(),
        ErrorCodes::OperationFailed);
    ASSERT_EQ(
        container_write::insert(
            operationContext(), recoveryUnit(), strContainer, span(stringKeys[0]), span(value))
            .code(),
        ErrorCodes::OperationFailed);
    ASSERT_EQ(container_write::insert(
                  operationContext(), recoveryUnit(), intContainer, intKeys, valueSpans)
                  .code(),
              ErrorCodes::OperationFailed);
    ASSERT_EQ(container_write::insert(
                  operationContext(), recoveryUnit(), strContainer, stringKeySpans, valueSpans)
                  .code(),
              ErrorCodes::OperationFailed);

    std::vector<BSONObj> raw;
    getNContainerInsertEntries(0, KeyKind::kInteger, raw);
}

// With container writes disabled the insert fails up front and nothing is logged.
TEST_F(ContainerWriteTest, InsertWithContainerWritesDisabledIsRejected) {
    Lock::GlobalLock lock{operationContext(), MODE_IX};
    // The guard also passes when the persistence provider forces container writes, so make sure
    // the feature flag is the only thing that could allow the write.
    ASSERT_FALSE(rss::ReplicatedStorageService::get(getServiceContext())
                     .getPersistenceProvider()
                     .mustUseContainerWrites());
    unittest::ServerParameterGuard disabled{"featureFlagContainerWrites", false};

    const std::string value = "v";
    ASSERT_THROWS_CODE(container_write::insert(
                           operationContext(), recoveryUnit(), integerContainer(), 1, span(value)),
                       DBException,
                       ErrorCodes::InvalidOptions);

    std::vector<BSONObj> raw;
    getNContainerInsertEntries(0, KeyKind::kInteger, raw);
}

// A node that cannot accept writes must not write to a container or log the write.
TEST_F(ContainerWriteTest, InsertOnNonPrimaryIsRejected) {
    Lock::GlobalLock lock{operationContext(), MODE_IX};
    ASSERT_OK(repl::ReplicationCoordinator::get(operationContext())
                  ->setFollowerMode(repl::MemberState::RS_SECONDARY));

    const std::string value = "v";
    ASSERT_THROWS_CODE(container_write::insert(
                           operationContext(), recoveryUnit(), integerContainer(), 1, span(value)),
                       DBException,
                       ErrorCodes::NotWritablePrimary);

    std::vector<BSONObj> raw;
    getNContainerInsertEntries(0, KeyKind::kInteger, raw);
}

}  // namespace
}  // namespace mongo
