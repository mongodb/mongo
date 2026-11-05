/**
 *    Copyright (C) 2026-present MongoDB, Inc.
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

#include "mongo/transport/grpc/serialization.h"

#include "mongo/rpc/message.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/shared_buffer.h"

#include <cstring>

#include <grpcpp/support/byte_buffer.h>
#include <grpcpp/support/slice.h>
#include <grpcpp/support/status.h>

namespace mongo::transport::grpc {
namespace {

constexpr size_t kHeaderSize = sizeof(mongo::MSGHEADER::Value);

// Builds a buffer of `capacity` bytes whose header declares a message length of
// `declaredLength`. Bytes are filled with a position-varying pattern (rather than a constant)
// so that a memcmp against the serialized output can catch a wrong start offset or misaligned
// copy, not just a size mismatch.
mongo::ConstSharedBuffer makeBuffer(size_t capacity, int32_t declaredLength) {
    auto buf = mongo::SharedBuffer::allocate(capacity);
    for (size_t i = 0; i < capacity; ++i) {
        buf.get()[i] = static_cast<char>(0xAA + (i % 64));
    }
    if (capacity >= kHeaderSize) {
        mongo::MsgData::View(buf.get()).setLen(declaredLength);
    }
    return buf;
}

TEST(GrpcSerializationTest, SerializeUsesDeclaredLengthNotCapacity) {
    constexpr size_t capacity = 64;
    constexpr int32_t declaredLength = kHeaderSize + 4;
    auto source = makeBuffer(capacity, declaredLength);

    ::grpc::ByteBuffer buffer;
    bool ownBuffer = false;
    auto status = ::grpc::SerializationTraits<mongo::ConstSharedBuffer, void>::Serialize(
        source, &buffer, &ownBuffer);

    ASSERT_TRUE(status.ok()) << status.error_message();
    ASSERT_EQUALS(buffer.Length(), static_cast<size_t>(declaredLength));

    ::grpc::Slice slice;
    ASSERT_TRUE(buffer.DumpToSingleSlice(&slice).ok());
    ASSERT_EQUALS(slice.size(), static_cast<size_t>(declaredLength));
    ASSERT_EQUALS(0, std::memcmp(slice.begin(), source.get(), declaredLength));
}

TEST(GrpcSerializationTest, SerializeRejectsBufferSmallerThanHeader) {
    auto source = makeBuffer(kHeaderSize - 1, 0);

    ::grpc::ByteBuffer buffer;
    bool ownBuffer = false;
    auto status = ::grpc::SerializationTraits<mongo::ConstSharedBuffer, void>::Serialize(
        source, &buffer, &ownBuffer);

    ASSERT_EQUALS(status.error_code(), ::grpc::StatusCode::INTERNAL);
}

TEST(GrpcSerializationTest, SerializeRejectsDeclaredLengthBelowHeaderSize) {
    auto source = makeBuffer(32, static_cast<int32_t>(kHeaderSize) - 1);

    ::grpc::ByteBuffer buffer;
    bool ownBuffer = false;
    auto status = ::grpc::SerializationTraits<mongo::ConstSharedBuffer, void>::Serialize(
        source, &buffer, &ownBuffer);

    ASSERT_EQUALS(status.error_code(), ::grpc::StatusCode::INTERNAL);
}

TEST(GrpcSerializationTest, SerializeRejectsNegativeDeclaredLength) {
    auto source = makeBuffer(32, -1);

    ::grpc::ByteBuffer buffer;
    bool ownBuffer = false;
    auto status = ::grpc::SerializationTraits<mongo::ConstSharedBuffer, void>::Serialize(
        source, &buffer, &ownBuffer);

    ASSERT_EQUALS(status.error_code(), ::grpc::StatusCode::INTERNAL);
}

TEST(GrpcSerializationTest, SerializeRejectsDeclaredLengthExceedingCapacity) {
    constexpr size_t capacity = 32;
    auto source = makeBuffer(capacity, static_cast<int32_t>(capacity) + 1);

    ::grpc::ByteBuffer buffer;
    bool ownBuffer = false;
    auto status = ::grpc::SerializationTraits<mongo::ConstSharedBuffer, void>::Serialize(
        source, &buffer, &ownBuffer);

    ASSERT_EQUALS(status.error_code(), ::grpc::StatusCode::INTERNAL);
}

TEST(GrpcSerializationTest, SerializeAcceptsDeclaredLengthEqualToCapacity) {
    constexpr size_t capacity = 32;
    auto source = makeBuffer(capacity, static_cast<int32_t>(capacity));

    ::grpc::ByteBuffer buffer;
    bool ownBuffer = false;
    auto status = ::grpc::SerializationTraits<mongo::ConstSharedBuffer, void>::Serialize(
        source, &buffer, &ownBuffer);

    ASSERT_TRUE(status.ok()) << status.error_message();
    ASSERT_EQUALS(buffer.Length(), capacity);
}

}  // namespace
}  // namespace mongo::transport::grpc
