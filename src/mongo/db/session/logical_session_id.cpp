/**
 *    Copyright (C) 2018-present MongoDB, Inc.
 *
 *    This program is free software: you can redistribute it and/or modify
 *    it under the terms of the Server Side Public License, version 1,
 *    as published by MongoDB, Inc.
 *
 *    This program is distributed in the hope that it will be useful,
 *    but WITHOUT ANY WARRANTY; without even the implied warranty of
 *    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *    Server Side Public License for more details.
 *
 *    You should have received a copy of the Server Side Public License
 *    along with this program. If not, see
 *    <http://www.mongodb.com/licensing/server-side-public-license>.
 *
 *    As a special exception, the copyright holders give permission to link the
 *    code of portions of this program with the OpenSSL library under certain
 *    conditions as described in each individual source file and distribute
 *    linked combinations including the program with the OpenSSL library. You
 *    must comply with the Server Side Public License in all respects for
 *    all of the code used other than as permitted herein. If you modify file(s)
 *    with this exception, you may extend this exception to your version of the
 *    file(s), but you are not obligated to do so. If you do not wish to do so,
 *    delete this exception statement from your version. If you delete this
 *    exception statement from all source files in the program, then also delete
 *    it in the license file.
 */

#include "mongo/db/session/logical_session_id.h"

#include "mongo/base/data_view.h"
#include "mongo/crypto/sha256_block.h"
#include "mongo/platform/random.h"

#include <array>
#include <cstring>

#include <boost/cstdint.hpp>
#include <boost/move/utility_core.hpp>
#include <boost/optional/optional.hpp>

namespace mongo {
namespace {

std::size_t keyedHash(const void* data, size_t len) {
    static const auto kKey = [] {
        std::array<uint8_t, 32> key;
        SecureRandom().fill(key.data(), key.size());
        return key;
    }();

    // Reuse one HMAC context per thread: setting one up costs about a quarter of each call.
    static thread_local HmacContext ctx;
    SHA256Block mac;
    SHA256Block::computeHmacWithCtx(&ctx,
                                    kKey.data(),
                                    kKey.size(),
                                    {ConstDataRange(static_cast<const char*>(data), len)},
                                    &mac);
    return ConstDataView(reinterpret_cast<const char*>(mac.data())).read<uint64_t>();
}

}  // namespace

std::size_t hashSessionUUID(const UUID& uuid) {
    const auto bytes = uuid.data();
    return keyedHash(bytes.data(), bytes.size());
}

std::size_t LogicalSessionIdHash::operator()(const LogicalSessionId& lsid) const {
    // Layout: id, uid, txnNumber flag and value, txnUUID flag and value. The flags keep an absent
    // field distinct from a present field whose bytes are all zero.
    constexpr size_t kUUIDLen = UUID::kNumBytes;
    constexpr size_t kUidLen = SHA256Block::kHashLength;
    std::array<uint8_t, kUUIDLen + kUidLen + 1 + sizeof(int64_t) + 1 + kUUIDLen> buf{};
    auto* p = buf.data();

    const auto id = lsid.getId().data();
    std::memcpy(p, id.data(), kUUIDLen);
    p += kUUIDLen;

    std::memcpy(p, lsid.getUid().data(), kUidLen);
    p += kUidLen;

    const auto txnNumber = lsid.getTxnNumber();
    *p++ = txnNumber.has_value();
    if (txnNumber) {
        const int64_t txnNumberValue = *txnNumber;
        std::memcpy(p, &txnNumberValue, sizeof(txnNumberValue));
    }
    p += sizeof(int64_t);

    const auto& txnUUID = lsid.getTxnUUID();
    *p++ = txnUUID.has_value();
    if (txnUUID) {
        const auto txnUUIDBytes = txnUUID->data();
        std::memcpy(p, txnUUIDBytes.data(), kUUIDLen);
    }

    return keyedHash(buf.data(), buf.size());
}


LogicalSessionId makeLogicalSessionIdForTest() {
    LogicalSessionId lsid;

    lsid.setId(UUID::gen());
    lsid.setUid(SHA256Block::computeHash({}));

    return lsid;
}

LogicalSessionId makeLogicalSessionIdWithTxnNumberAndUUIDForTest(
    boost::optional<LogicalSessionId> parentLsid, boost::optional<TxnNumber> parentTxnNumber) {
    auto lsid = parentLsid ? LogicalSessionId(parentLsid->getId(), parentLsid->getUid())
                           : makeLogicalSessionIdForTest();
    lsid.setTxnUUID(UUID::gen());
    lsid.setTxnNumber(parentTxnNumber ? *parentTxnNumber : 0);
    return lsid;
}

LogicalSessionId makeLogicalSessionIdWithTxnUUIDForTest(
    boost::optional<LogicalSessionId> parentLsid) {
    auto lsid = parentLsid ? LogicalSessionId(parentLsid->getId(), parentLsid->getUid())
                           : makeLogicalSessionIdForTest();
    lsid.setTxnUUID(UUID::gen());
    return lsid;
}

LogicalSessionRecord makeLogicalSessionRecordForTest() {
    LogicalSessionRecord record{};

    record.setId(makeLogicalSessionIdForTest());

    return record;
}

OperationSessionInfoFromClient::OperationSessionInfoFromClient(
    LogicalSessionFromClient lsidFromClient) {
    setSessionId(std::move(lsidFromClient));
}

OperationSessionInfoFromClient::OperationSessionInfoFromClient(LogicalSessionId lsid,
                                                               boost::optional<TxnNumber> txnNumber)
    : OperationSessionInfoFromClient([&] {
          LogicalSessionFromClient lsidFromClient(lsid.getId());
          lsidFromClient.setUid(lsid.getUid());
          lsidFromClient.setTxnNumber(lsid.getTxnNumber());
          lsidFromClient.setTxnUUID(lsid.getTxnUUID());
          return lsidFromClient;
      }()) {
    setTxnNumber(std::move(txnNumber));
}

}  // namespace mongo
