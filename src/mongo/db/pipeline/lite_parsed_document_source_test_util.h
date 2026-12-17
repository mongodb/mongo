// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

/**
 * Test-only helpers for registering LiteParsed stage parsers.
 */

#pragma once

#include "mongo/db/pipeline/lite_parsed_document_source.h"

#include <string>
#include <utility>

namespace mongo {

/**
 * RAII handle over a stage name in the LiteParsed parser map. Registers a parser under the name
 * and unregisters it on destruction, so a test's registrations cannot leak into later tests.
 *
 * The parser map is a process global and is not thread safe, so this handle is only safe to use
 * from single-threaded unit tests.
 */
class [[nodiscard]] ScopedParserRegistration {
public:
    /**
     * Takes ownership of 'stageName', unregistering it on destruction. Registers nothing itself:
     * use one of the register* factories below, or call registerParser/registerFallbackParser
     * directly.
     */
    explicit ScopedParserRegistration(std::string stageName)
        : _stageName(std::move(stageName)), _owns(true) {}

    /**
     * Registers 'parserInfo' as the primary parser for 'stageName' and unregisters 'stageName' on
     * destruction. Requires an unused, nonempty stage name, since unregistering erases the whole
     * entry.
     */
    static ScopedParserRegistration registerPrimary(
        std::string stageName, LiteParsedDocumentSource::LiteParserInfo parserInfo) {
        tassert(13993300,
                "Stage name must be nonempty and not already registered",
                !stageName.empty() &&
                    !LiteParsedDocumentSource::getParserMap().contains(stageName));
        ScopedParserRegistration guard(stageName);
        LiteParsedDocumentSource::registerParser(stageName, std::move(parserInfo));
        return guard;
    }

    /**
     * Registers 'parserInfo' as a fallback parser for 'stageName' and unregisters 'stageName' on
     * destruction. Requires an unused, nonempty stage name, since unregistering erases the whole
     * entry.
     */
    static ScopedParserRegistration registerFallback(
        std::string stageName,
        FeatureFlag* parserFeatureFlag,
        LiteParsedDocumentSource::LiteParserInfo parserInfo) {
        tassert(13993301,
                "Stage name must be nonempty and not already registered",
                !stageName.empty() &&
                    !LiteParsedDocumentSource::getParserMap().contains(stageName));
        ScopedParserRegistration guard(stageName);
        LiteParsedDocumentSource::registerFallbackParser(
            stageName, parserFeatureFlag, std::move(parserInfo));
        return guard;
    }

    ScopedParserRegistration(const ScopedParserRegistration&) = delete;
    ScopedParserRegistration& operator=(const ScopedParserRegistration&) = delete;

    ScopedParserRegistration(ScopedParserRegistration&& other) noexcept
        : _stageName(std::exchange(other._stageName, std::string{})),
          _owns(std::exchange(other._owns, false)) {}

    ScopedParserRegistration& operator=(ScopedParserRegistration&& other) noexcept {
        if (this != &other) {
            _unregister();
            _stageName = std::exchange(other._stageName, std::string{});
            _owns = std::exchange(other._owns, false);
        }
        return *this;
    }

    ~ScopedParserRegistration() {
        _unregister();
    }

private:
    void _unregister() {
        if (_owns) {
            LiteParsedDocumentSource::unregisterParser_forTest(_stageName);
            _owns = false;
        }
    }

    std::string _stageName;
    bool _owns = false;
};

}  // namespace mongo
