// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

/**
 * Test-only helpers for registering extension stage rules.
 */

#pragma once

#include "mongo/db/extension/host/document_source_extension_optimizable.h"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mongo::extension::host {

/**
 * RAII handle over a stage name in the process-global stage-rules registry. Registers rules for
 * the name and unregisters them on destruction, so a test's registrations cannot leak into later
 * tests.
 *
 * The registry is a process global and is not thread safe, so this handle is only safe to use from
 * single-threaded unit tests.
 */
class [[nodiscard]] ScopedStageRulesRegistration {
public:
    /**
     * Takes ownership of 'stageName', unregistering its rules on destruction. Registers nothing
     * itself: use registerRules below or call registerStageRules directly.
     */
    explicit ScopedStageRulesRegistration(std::string_view stageName)
        : _stageName(stageName), _owns(true) {}

    /**
     * Registers 'rules' for 'stageName' and unregisters them on destruction. The handle is armed
     * only after registration succeeds, so it never erases rules it did not register.
     */
    static ScopedStageRulesRegistration registerRules(
        std::string_view stageName, const std::vector<PipelineRewriteRule>& rules) {
        DocumentSourceExtensionOptimizable::registerStageRules(stageName, rules);
        return ScopedStageRulesRegistration(stageName);
    }

    ScopedStageRulesRegistration(const ScopedStageRulesRegistration&) = delete;
    ScopedStageRulesRegistration& operator=(const ScopedStageRulesRegistration&) = delete;

    ScopedStageRulesRegistration(ScopedStageRulesRegistration&& other) noexcept
        : _stageName(std::exchange(other._stageName, std::string{})),
          _owns(std::exchange(other._owns, false)) {}

    ScopedStageRulesRegistration& operator=(ScopedStageRulesRegistration&& other) noexcept {
        if (this != &other) {
            _unregister();
            _stageName = std::exchange(other._stageName, std::string{});
            _owns = std::exchange(other._owns, false);
        }
        return *this;
    }

    ~ScopedStageRulesRegistration() {
        _unregister();
    }

private:
    void _unregister() {
        if (_owns) {
            DocumentSourceExtensionOptimizable::unregisterStageRules_forTest(_stageName);
            _owns = false;
        }
    }

    std::string _stageName;
    bool _owns = false;
};

}  // namespace mongo::extension::host
