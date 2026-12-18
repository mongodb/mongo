// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/transport/unix_domain_socket_test_util.h"

#include "mongo/logv2/log.h"

#include <cerrno>
#include <cstdlib>
#include <system_error>
#include <utility>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kTest

namespace mongo {

UnixDomainSocketTempDir::UnixDomainSocketTempDir(std::string pathPattern) {
    if (::mkdtemp(pathPattern.data()) == nullptr) {
        const int error = errno;
        throw std::system_error(error, std::system_category(), "mkdtemp failed for " + pathPattern);
    }
    // `mkdtemp` modified `pathPattern` in place.
    _path = std::move(pathPattern);
}

UnixDomainSocketTempDir::~UnixDomainSocketTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(_path, ec);
    if (ec) {
        LOGV2_WARNING(6121801,
                      "error encountered recursively deleting directory '{path}': {error}. "
                      "Ignoring and continuing.",
                      "path"_attr = _path.string(),
                      "error"_attr = ec.message());
    }
}

}  // namespace mongo

#undef MONGO_LOGV2_DEFAULT_COMPONENT
