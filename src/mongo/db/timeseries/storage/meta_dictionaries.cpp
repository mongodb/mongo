// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/timeseries/storage/meta_dictionaries.h"

#include "mongo/base/data_range_cursor.h"
#include "mongo/base/data_type_endian.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/rss/replicated_storage_service.h"
#include "mongo/db/shard_role/lock_manager/d_concurrency.h"
#include "mongo/db/shard_role/lock_manager/exception_util.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/storage/container.h"
#include "mongo/db/storage/exceptions.h"
#include "mongo/db/storage/ident.h"
#include "mongo/db/storage/kv/kv_engine.h"
#include "mongo/db/storage/record_store.h"
#include "mongo/db/storage/storage_engine.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/util/fail_point.h"

#include <array>
#include <functional>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace mongo::timeseries::storage {
namespace {

MONGO_FAIL_POINT_DEFINE(failAfterFirstMetaDictionaryCreation);
MONGO_FAIL_POINT_DEFINE(failAfterFirstMetaDictionaryInsert);

/**
 * Returns an owned binary key: [2-byte big-endian time partition][complete normalized BSON object].
 * TODO SERVER-141945 - enforce size limit on normalizedMetadata.
 */
std::string makeForwardDictionaryKey(uint16_t timePartition, const BSONObj& normalizedMetadata) {
    std::string key(sizeof(timePartition) + normalizedMetadata.objsize(), '\0');
    DataRangeCursor cursor(key);
    cursor.writeAndAdvance(BigEndian(timePartition));
    cursor.writeAndAdvance(normalizedMetadata);
    return key;
}

/**
 * Returns an owned six-byte binary key: [2-byte time partition][4-byte metadata index].
 */
std::array<char, 6> makeReverseDictionaryKey(uint16_t timePartition, uint32_t metadataIndex) {
    std::array<char, 6> key;
    DataRangeCursor cursor(key);
    cursor.writeAndAdvance(BigEndian(timePartition));
    cursor.writeAndAdvance(BigEndian(metadataIndex));
    return key;
}

/**
 * Returns the metadata index as four big-endian bytes.
 */
std::array<char, 4> metadataIndexToContainerValue(uint32_t metadataIndex) {
    std::array<char, 4> value;
    DataRangeCursor cursor(value);
    cursor.writeAndAdvance(BigEndian(metadataIndex));
    return value;
}

/**
 * Returns an unowned view of the complete BSON object for the reverse-dictionary value.
 */
std::span<const char> bsonToSpan(const BSONObj& obj) {
    return {obj.objdata(), static_cast<size_t>(obj.objsize())};
}

void throwIfFailpointEnabled(FailPoint& failPoint) {
    failPoint.execute([](const BSONObj& data) {
        if (data.getBoolField("writeConflict")) {
            throwWriteConflictException("Injected metadata dictionary write conflict");
        }
        uasserted(ErrorCodes::OperationFailed, "Injected metadata dictionary failure");
    });
}

Status createDictionary(OperationContext* opCtx,
                        const NamespaceString& nss,
                        std::string_view ident) {
    auto* storageEngine = opCtx->getServiceContext()->getStorageEngine();
    auto& ru = *shard_role_details::getRecoveryUnit(opCtx);

    // An earlier attempt may have rolled back and scheduled this ident for deletion. Complete the
    // pending drop before trying to create it again.
    if (auto status = storageEngine->immediatelyCompletePendingDrop(opCtx, ident); !status.isOK()) {
        return status;
    }

    const auto& provider = rss::ReplicatedStorageService::get(opCtx).getPersistenceProvider();
    auto status = storageEngine->getEngine()->createRecordStore(
        provider, ru, nss, ident, RecordStore::Options{.keyFormat = KeyFormat::String});
    if (status.isOK()) {
        // In case of failure, drop the table that we tried to create.
        ru.onRollback([ident = std::string(ident)](OperationContext* opCtx) {
            opCtx->getServiceContext()->getStorageEngine()->addDropPendingIdent(
                StorageEngine::Immediate{}, std::make_shared<Ident>(ident));
        });
    }
    return status;
}

std::unique_ptr<RecordStore> openDictionary(OperationContext* opCtx,
                                            const NamespaceString& nss,
                                            std::string_view ident) {
    auto rs = opCtx->getServiceContext()->getStorageEngine()->getEngine()->getRecordStore(
        opCtx,
        nss,
        ident,
        RecordStore::Options{.keyFormat = KeyFormat::String},
        /*uuid=*/boost::none);
    invariant(rs);
    return rs;
}

Status checkLoneDictionaryIsEmpty(OperationContext* opCtx, RecordStore& rs) {
    auto cursor = rs.getCursor(opCtx, *shard_role_details::getRecoveryUnit(opCtx));
    if (cursor->next()) {
        return Status(ErrorCodes::Error{14070800},
                      "A non-empty metadata dictionary exists without its partner: " +
                          std::string(rs.getIdent()));
    }
    // TODO SERVER-114575: Investigate whether layered table drops can still report success but
    // leave an empty ident behind.
    return Status::OK();
}

}  // namespace

MetaDictionaries::MetaDictionaries(const NamespaceString& nss,
                                   const UUID& collectionUUID,
                                   std::unique_ptr<RecordStore> forward,
                                   std::unique_ptr<RecordStore> reverse)
    : _nss(nss),
      _collectionUUID(collectionUUID),
      _forward(std::move(forward)),
      _reverse(std::move(reverse)) {}

MetaDictionaries::~MetaDictionaries() = default;
MetaDictionaries::MetaDictionaries(MetaDictionaries&&) noexcept = default;
MetaDictionaries& MetaDictionaries::operator=(MetaDictionaries&&) noexcept = default;

StatusWith<MetaDictionaries> MetaDictionaries::create(OperationContext* opCtx,
                                                      const NamespaceString& nss,
                                                      const UUID& collectionUUID) {
    Lock::GlobalLock lock(
        opCtx,
        MODE_IX,
        Lock::GlobalLockOptions{.explicitIntent =
                                    rss::consensus::IntentRegistry::Intent::LocalWrite});
    const auto forwardIdent = "internal-timeseriesMetaForward-" + collectionUUID.toString();
    const auto reverseIdent = "internal-timeseriesMetaReverse-" + collectionUUID.toString();

    return writeConflictRetry(
        opCtx, "createMetaDictionaries", nss, [&]() -> StatusWith<MetaDictionaries> {
            WriteUnitOfWork wuow(opCtx);
            const auto forwardStatus = createDictionary(opCtx, nss, forwardIdent);
            if (!forwardStatus.isOK() && forwardStatus != ErrorCodes::ObjectAlreadyExists) {
                return forwardStatus;
            }

            throwIfFailpointEnabled(failAfterFirstMetaDictionaryCreation);
            const auto reverseStatus = createDictionary(opCtx, nss, reverseIdent);
            if (!reverseStatus.isOK() && reverseStatus != ErrorCodes::ObjectAlreadyExists) {
                return reverseStatus;
            }

            auto forward = openDictionary(opCtx, nss, forwardIdent);
            auto reverse = openDictionary(opCtx, nss, reverseIdent);
            if (forwardStatus == ErrorCodes::ObjectAlreadyExists && reverseStatus.isOK()) {
                if (auto status = checkLoneDictionaryIsEmpty(opCtx, *forward); !status.isOK()) {
                    return status;
                }
            } else if (reverseStatus == ErrorCodes::ObjectAlreadyExists && forwardStatus.isOK()) {
                if (auto status = checkLoneDictionaryIsEmpty(opCtx, *reverse); !status.isOK()) {
                    return status;
                }
            }

            wuow.commit();
            return MetaDictionaries(nss, collectionUUID, std::move(forward), std::move(reverse));
        });
}

Status MetaDictionaries::addEntry(OperationContext* opCtx,
                                  uint32_t timePartition,
                                  const BSONObj& normalizedMetadata,
                                  uint32_t metadataIndex) {
    if (timePartition > std::numeric_limits<uint16_t>::max()) {
        return Status(ErrorCodes::BadValue,
                      "Metadata dictionary time partition must fit in 16 bits");
    }

    const auto partition = static_cast<uint16_t>(timePartition);
    const auto forwardKey = makeForwardDictionaryKey(partition, normalizedMetadata);
    const auto reverseKey = makeReverseDictionaryKey(partition, metadataIndex);
    const auto forwardValue = metadataIndexToContainerValue(metadataIndex);
    const auto reverseValue = bsonToSpan(normalizedMetadata);

    Lock::GlobalLock lock(
        opCtx,
        MODE_IX,
        Lock::GlobalLockOptions{.explicitIntent =
                                    rss::consensus::IntentRegistry::Intent::LocalWrite});
    return writeConflictRetry(opCtx, "addEntryToMetaDictionaries", _nss, [&] {
        WriteUnitOfWork wuow(opCtx);
        auto& forward =
            std::get<std::reference_wrapper<StringKeyedContainer>>(_forward->getContainer()).get();
        auto& reverse =
            std::get<std::reference_wrapper<StringKeyedContainer>>(_reverse->getContainer()).get();
        auto& ru = *shard_role_details::getRecoveryUnit(opCtx);

        if (auto status =
                forward.insert(ru, forwardKey, forwardValue, container::ExistingKeyPolicy::reject);
            !status.isOK()) {
            return status;
        }
        throwIfFailpointEnabled(failAfterFirstMetaDictionaryInsert);
        if (auto status =
                reverse.insert(ru, reverseKey, reverseValue, container::ExistingKeyPolicy::reject);
            !status.isOK()) {
            return status;
        }
        wuow.commit();
        return Status::OK();
    });
}

}  // namespace mongo::timeseries::storage
