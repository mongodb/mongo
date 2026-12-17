// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

/**
 * Test-only helpers for extension stub-command registration.
 */

#pragma once

#include "mongo/db/extension/host/stub_commands.h"

#include <string>
#include <utility>

namespace mongo::extension::host {

/**
 * RAII handle over a name in stub-command map. Registers a stub under the name and unregisters it
 * on destruction, so a test's stubs cannot leak into later tests.
 *
 * The stub map is a process global and is not thread safe, so this handle is only safe to use from
 * single-threaded unit tests.
 */
class [[nodiscard]] ScopedStubCommandRegistration {
public:
    /**
     * Takes ownership of 'commandName', unregistering it on destruction. Registers nothing itself:
     * use registerStub below or call registerStubCommand directly.
     */
    explicit ScopedStubCommandRegistration(std::string commandName)
        : ScopedStubCommandRegistration(std::move(commandName), /*owns=*/true) {}

    /**
     * Registers a stub for 'commandName' that fails with 'message', and unregisters 'commandName'
     * on destruction. If a stub already exists for the name, the registration is skipped and the
     * returned handle is inactive, so it does not erase a stub it did not register.
     */
    static ScopedStubCommandRegistration registerStub(std::string commandName,
                                                      std::string message) {
        const bool inserted = getStubCommandError(commandName) == boost::none;
        registerStubCommand(commandName, std::move(message));
        return ScopedStubCommandRegistration(std::move(commandName), inserted);
    }

    ScopedStubCommandRegistration(const ScopedStubCommandRegistration&) = delete;
    ScopedStubCommandRegistration& operator=(const ScopedStubCommandRegistration&) = delete;

    ScopedStubCommandRegistration(ScopedStubCommandRegistration&& other) noexcept
        : _commandName(std::exchange(other._commandName, std::string{})),
          _owns(std::exchange(other._owns, false)) {}

    ScopedStubCommandRegistration& operator=(ScopedStubCommandRegistration&& other) noexcept {
        if (this != &other) {
            _unregister();
            _commandName = std::exchange(other._commandName, std::string{});
            _owns = std::exchange(other._owns, false);
        }
        return *this;
    }

    ~ScopedStubCommandRegistration() {
        _unregister();
    }

private:
    ScopedStubCommandRegistration(std::string commandName, bool owns)
        : _commandName(std::move(commandName)), _owns(owns) {}

    void _unregister() {
        if (_owns) {
            unregisterStubCommand_forTest(_commandName);
            _owns = false;
        }
    }

    std::string _commandName;
    bool _owns = false;
};

}  // namespace mongo::extension::host
