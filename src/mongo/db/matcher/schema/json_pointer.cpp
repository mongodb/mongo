// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/matcher/schema/json_pointer.h"

#include "mongo/util/assert_util.h"
#include "mongo/util/str.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

namespace {


// Unescapes a single JSON Pointer segment in one pass: '~1' becomes '/', '~0' becomes '~', and
// any other '~' is rejected. Decoding left to right means '~01' yields '~1', as RFC 6901
// requires.
std::string replaceEscapeChars(std::string_view str) {
    std::string out;
    out.reserve(str.size());
    for (size_t i = 0; i < str.size(); ++i) {
        if (str[i] != '~') {
            out.push_back(str[i]);
            continue;
        }
        uassert(51063,
                "JSONPointer cannot contain unescaped ~ character",
                i + 1 < str.size() && (str[i + 1] == '0' || str[i + 1] == '1'));
        out.push_back(str[i + 1] == '1' ? '/' : '~');
        ++i;
    }
    return out;
}
}  // namespace

namespace mongo {

JSONPointer::JSONPointer(std::string ptr) {
    // Check if pointer specifies root.
    uassert(51064, "Empty JSONPointers are not supported", ptr.length() != 0);
    uassert(51065, "JSONPointer must start with a '/'", ptr[0] == '/');
    std::string_view ptrView{ptr};
    size_t startOfKeyIndex = 1;
    size_t nextSlashIndex = 0;
    while ((nextSlashIndex = ptrView.find('/', startOfKeyIndex)) != std::string_view::npos) {
        _parsed.push_back(
            replaceEscapeChars(ptrView.substr(startOfKeyIndex, nextSlashIndex - startOfKeyIndex)));
        uassert(51067,
                str::stream() << "JSONPointer exceeds maximum depth of " << kMaxJSONPointerDepth,
                _parsed.size() <= kMaxJSONPointerDepth);
        startOfKeyIndex = nextSlashIndex + 1;
    }
    // Parse the last key.
    _parsed.push_back(replaceEscapeChars(ptrView.substr(startOfKeyIndex)));
    uassert(51069,
            str::stream() << "JSONPointer exceeds maximum depth of " << kMaxJSONPointerDepth,
            _parsed.size() <= kMaxJSONPointerDepth);

    _original = std::move(ptr);
}

BSONElement JSONPointer::evaluate(const BSONObj& obj) const {
    auto curObj = obj;
    int numKeys = _parsed.size();
    for (int i = 0; i < numKeys; ++i) {
        auto key = _parsed[i];
        auto nextElem = curObj[key];
        if (!nextElem) {
            break;
        }

        // if this is the last key, return the found element.
        if (i == numKeys - 1) {
            return nextElem;
        }
        // If this is not the last key, and the current element is not an object with
        // keys, pointer does not match.
        if (!nextElem.isABSONObj()) {
            break;
        }
        // This relies on the behavior that a BSONArray is formatted as a BSONObj with numeric,
        // ascending keys.
        curObj = nextElem.embeddedObject();
    }

    return BSONElement();
}

}  // namespace mongo
