// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/base/status.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/util/modules.h"

#include <cstdint>
#include <string_view>

namespace mongo {
namespace write_ops {
using namespace std::literals::string_view_literals;

/**
 * This class is IDL-looking and it abstracts the vagaries of how write errors are reported in write
 * commands, which is not consistent across different errors.
 *
 * Specifically, certain errors (such as DuplicateKey, StaleConfig) store the error information
 * inline with the write error object's BSON, whereas others place it under an errInfo field. This
 * model doesn't fit with IDL, which does not have support for placing fields at the same level as
 * the owning object.
 */
class [[MONGO_MOD_PUBLIC]] WriteError {
public:
    static constexpr auto kIndexFieldName = "index"sv;
    static constexpr auto kCodeFieldName = "code"sv;
    static constexpr auto kErrmsgFieldName = "errmsg"sv;
    // Error details nested under this field are surfaced to users by drivers; fields placed
    // elsewhere on the write error are dropped before reaching the user.
    static constexpr auto kErrInfoFieldName = "errInfo"sv;

    static WriteError parse(const BSONObj& obj);
    BSONObj serialize() const;

    WriteError(int32_t index, Status status);

    int32_t getIndex() const {
        return _index;
    }
    void setIndex(int32_t index) {
        _index = index;
    }

    const Status& getStatus() const {
        return _status;
    }
    void setStatus(const Status& status) {
        _status = status;
    }

private:
    int32_t _index;
    Status _status;
};

}  // namespace write_ops
}  // namespace mongo
