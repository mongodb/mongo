// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/single_doc_lookup/lookup_target.h"

#include "mongo/unittest/unittest.h"
#include "mongo/util/overloaded_visitor.h"

#include <variant>

namespace mongo::exec::agg {
namespace {

TEST(SingleDocumentLookupTargetTest, ByNamespaceCarriesOnlyTheNamespace) {
    const auto nss = NamespaceString::createNamespaceString_forTest("testdb.testcoll");
    auto target = SingleDocumentLookupTarget::byNamespace(nss);

    ASSERT_TRUE(std::holds_alternative<SingleDocumentLookupTarget::ByNamespace>(target.kind));
    ASSERT_FALSE(target.isUUIDKeyed());
    ASSERT_EQ(target.nss(), nss);
    ASSERT_FALSE(target.expectedUUID());
}

TEST(SingleDocumentLookupTargetTest, ByNamespaceWithUUIDCarriesAnIdentityCheck) {
    const auto nss = NamespaceString::createNamespaceString_forTest("testdb.testcoll");
    const auto uuid = UUID::gen();
    auto target = SingleDocumentLookupTarget::byNamespaceWithUUID(nss, uuid);

    ASSERT_TRUE(
        std::holds_alternative<SingleDocumentLookupTarget::ByNamespaceWithUUID>(target.kind));
    ASSERT_FALSE(target.isUUIDKeyed());
    ASSERT_EQ(target.nss(), nss);
    ASSERT(target.expectedUUID() == boost::optional<UUID>(uuid));
}

TEST(SingleDocumentLookupTargetTest, ByUUIDCarriesTheEventNamespaceAndAnIdentity) {
    const auto nss = NamespaceString::createNamespaceString_forTest("testdb.testcoll");
    const auto uuid = UUID::gen();
    auto target = SingleDocumentLookupTarget::byUUID(nss, uuid);

    ASSERT_TRUE(std::holds_alternative<SingleDocumentLookupTarget::ByUUID>(target.kind));
    ASSERT_TRUE(target.isUUIDKeyed());
    // The namespace is the event's (possibly stale) one, kept for eligibility and to scope the
    // acquisition's database. expectedUUID() also reports the UUID so a cached acquisition can be
    // revalidated when a batch spans a UUID change.
    ASSERT_EQ(target.nss(), nss);
    ASSERT_EQ(target.dbName(), nss.dbName());
    ASSERT(target.expectedUUID() == boost::optional<UUID>(uuid));
    ASSERT_EQ(std::get<SingleDocumentLookupTarget::ByUUID>(target.kind).uuid, uuid);
}

TEST(SingleDocumentLookupTargetTest, NamespaceIsOwnedByValueAcrossCopies) {
    // NamespaceString is an interned value type: each arm must own its namespace, so a target
    // copied or moved out of a temporary still reports the right namespace.
    auto makeTarget = [] {
        return SingleDocumentLookupTarget::byUUID(
            NamespaceString::createNamespaceString_forTest("testdb.testcoll"), UUID::gen());
    };

    auto moved = makeTarget();
    const auto nss = moved.nss();
    auto copied = moved;
    ASSERT_EQ(copied.nss(), nss);
    ASSERT_TRUE(copied.isUUIDKeyed());
}

TEST(SingleDocumentLookupTargetTest, KindIsVisitableWithOverloadedVisitor) {
    const auto nss = NamespaceString::createNamespaceString_forTest("testdb.testcoll");
    const auto uuid = UUID::gen();
    const auto visitor = OverloadedVisitor{
        [&](const SingleDocumentLookupTarget::ByNamespace& arm) { return arm.nss == nss; },
        [&](const SingleDocumentLookupTarget::ByNamespaceWithUUID& arm) {
            return arm.uuid == uuid && arm.nss == nss;
        },
        [&](const SingleDocumentLookupTarget::ByUUID& arm) {
            return arm.uuid == uuid && arm.nss == nss;
        },
    };

    ASSERT_TRUE(std::visit(visitor, SingleDocumentLookupTarget::byNamespace(nss).kind));
    ASSERT_TRUE(
        std::visit(visitor, SingleDocumentLookupTarget::byNamespaceWithUUID(nss, uuid).kind));
    ASSERT_TRUE(std::visit(visitor, SingleDocumentLookupTarget::byUUID(nss, uuid).kind));
}

}  // namespace
}  // namespace mongo::exec::agg
