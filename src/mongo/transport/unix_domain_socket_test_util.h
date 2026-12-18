// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include <filesystem>
#include <string>

namespace mongo {

/*
 * A temporary directory under `/tmp`, for tests that create unix domain sockets. Unix domain
 * socket paths must fit in `sun_path`, and `unittest::TempDir` uses `TMPDIR`, which can be long.
 *
 * Throws if the directory can't be created under `pathPattern`. The directory is deleted when this
 * object is destroyed. A failed deletion is logged and otherwise ignored, as in
 * `unittest::TempDir`.
 *
 * Not compiled on Windows. The BUILD target is incompatible with Windows.
 */
class UnixDomainSocketTempDir {
public:
    explicit UnixDomainSocketTempDir(std::string pathPattern = "/tmp/SocketTest-XXXXXX");
    ~UnixDomainSocketTempDir();

    UnixDomainSocketTempDir(const UnixDomainSocketTempDir&) = delete;
    UnixDomainSocketTempDir& operator=(const UnixDomainSocketTempDir&) = delete;

    const std::filesystem::path& path() const {
        return _path;
    }

private:
    std::filesystem::path _path;
};

}  // namespace mongo
