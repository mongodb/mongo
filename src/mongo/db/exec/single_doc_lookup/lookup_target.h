// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/namespace_string.h"
#include "mongo/util/uuid.h"

#include <utility>
#include <variant>

#include <boost/optional/optional.hpp>

namespace mongo::exec::agg {

/**
 * Identifies the collection a single-document lookup targets.
 *
 * The three forms have genuinely different semantics, so they are enumerated rather than encoded
 * in a pair of loosely-typed parameters:
 *
 *  - ByNamespace: acquire the collection by name. No identity check.
 *  - ByNamespaceWithUUID: acquire by name and require the acquired collection's UUID to equal
 *    'uuid'. A mismatch reports not-found -- the 'matchCollectionUUIDForUpdateLookup' behavior
 *    (the namespace was dropped and recreated under the same name).
 *  - ByUUID: acquire the collection by UUID alone. The shard role resolves the UUID to the
 *    collection's current namespace, so a rename does not break the lookup.
 *
 * Every form carries the namespace the event referred to ('nss'). For the namespace-keyed forms
 * that is the collection to read from; for the UUID-keyed form it is the event's (possibly stale)
 * namespace, whose database still scopes the acquisition -- a rename keeps the database.
 */
struct SingleDocumentLookupTarget {
    struct ByNamespace {
        NamespaceString nss;
    };
    struct ByNamespaceWithUUID {
        NamespaceString nss;
        UUID uuid;
    };
    struct ByUUID {
        NamespaceString nss;
        UUID uuid;
    };

    using target = std::variant<ByNamespace, ByNamespaceWithUUID, ByUUID>;

    static SingleDocumentLookupTarget byNamespace(NamespaceString nss) {
        return SingleDocumentLookupTarget{ByNamespace{std::move(nss)}};
    }
    static SingleDocumentLookupTarget byNamespaceWithUUID(NamespaceString nss, UUID uuid) {
        return SingleDocumentLookupTarget{ByNamespaceWithUUID{std::move(nss), uuid}};
    }
    static SingleDocumentLookupTarget byUUID(NamespaceString nss, UUID uuid) {
        return SingleDocumentLookupTarget{ByUUID{std::move(nss), uuid}};
    }

    /** True when the collection is identified by UUID alone; the event namespace is still carried.
     */
    bool isUUIDKeyed() const {
        return std::holds_alternative<ByUUID>(kind);
    }

    /**
     * The namespace the event referred to. For the namespace-keyed forms this is the collection to
     * read from; for the UUID-keyed form it is the event's namespace, which the eligibility still
     * runs against and whose database scopes the acquisition.
     *
     * Returned by const reference to the member (which owns the namespace by value): callers must
     * not retain the reference past the target's lifetime.
     */
    const NamespaceString& nss() const {
        return std::visit([](const auto& arm) -> const NamespaceString& { return arm.nss; }, kind);
    }

    /**
     * The database that scopes the lookup. For ByUUID this is the only part of the event namespace
     * used by the acquisition (which resolves the UUID within this database); the collection part
     * is retained for the shared eligibility and logging paths.
     */
    const DatabaseName& dbName() const {
        return nss().dbName();
    }

    /**
     * The UUID the acquired collection must have, for either UUID-carrying form. boost::none for
     * ByNamespace, which does not check identity. For ByUUID the acquisition itself is by UUID,
     * but reporting it here also lets a cached acquisition be revalidated on later lookups.
     */
    boost::optional<UUID> expectedUUID() const {
        if (const auto* byNsUuid = std::get_if<ByNamespaceWithUUID>(&kind)) {
            return byNsUuid->uuid;
        }
        if (const auto* byUuid = std::get_if<ByUUID>(&kind)) {
            return byUuid->uuid;
        }
        return boost::none;
    }

    /** The target kind. */
    target kind;
};

}  // namespace mongo::exec::agg
