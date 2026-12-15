// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/session/logical_session_id.h"

#include "mongo/base/data_view.h"
#include "mongo/crypto/sha256_block.h"
#include "mongo/platform/random.h"

#include <array>
#include <cstdint>
#include <cstring>

#include <boost/cstdint.hpp>
#include <boost/move/utility_core.hpp>
#include <boost/optional/optional.hpp>

// siphash is compiled as C, so its declaration needs C linkage.
extern "C" {
#include <siphash.h>
}

namespace mongo {
namespace {

std::size_t keyedHash(const void* data, size_t len) {
    static const auto kKey = [] {
        std::array<uint8_t, 16> key;
        SecureRandom().fill(key.data(), key.size());
        return key;
    }();

    std::array<uint8_t, 8> out;
    siphash(data, len, kKey.data(), out.data(), out.size());
    return ConstDataView(reinterpret_cast<const char*>(out.data())).read<uint64_t>();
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
