// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/json.h"
#include "mongo/db/dbdirectclient.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/shard_role/shard_catalog/catalog_test_fixture.h"
#include "mongo/unittest/unittest.h"

namespace mongo {
namespace repl {

// Forward declaration — implemented in apply_ops_cmd.cpp
BSONObj removeRidFieldFromOps(const BSONObj& applyOpsObj);

namespace {

// ---------------------------------------------------------------------------
// Single-level
// ---------------------------------------------------------------------------

TEST(RemoveRidFieldFromOpsTest, CommandOpRidIsStripped) {
    // A "c" op that is NOT a nested applyOps must also have its "rid" field removed.
    auto cmd = fromjson("{applyOps: [{op: 'c', ns: 'db.$cmd', o: {create: 'coll'}, rid: 11}]}");
    auto expected = fromjson("{applyOps: [{op: 'c', ns: 'db.$cmd', o: {create: 'coll'}}]}");

    ASSERT_BSONOBJ_EQ(removeRidFieldFromOps(cmd), expected);
}

TEST(RemoveRidFieldFromOpsTest, MultipleInsertUpdateDeleteWithRidAllStripped) {
    // All three write op types in a flat batch: every "rid" must be removed.
    auto cmd = fromjson(
        "{applyOps: ["
        "  {op: 'i', ns: 'db.coll', o: {_id: 1}, rid: 1},"
        "  {op: 'u', ns: 'db.coll', o: {$set: {a: 1}}, o2: {_id: 1}, rid: 2},"
        "  {op: 'd', ns: 'db.coll', o: {_id: 2}, rid: 3}"
        "]}");
    auto expected = fromjson(
        "{applyOps: ["
        "  {op: 'i', ns: 'db.coll', o: {_id: 1}},"
        "  {op: 'u', ns: 'db.coll', o: {$set: {a: 1}}, o2: {_id: 1}},"
        "  {op: 'd', ns: 'db.coll', o: {_id: 2}}"
        "]}");

    ASSERT_BSONOBJ_EQ(removeRidFieldFromOps(cmd), expected);
}

TEST(RemoveRidFieldFromOpsTest, MixOfCRUDWithRidAndCommandOpWithRid) {
    // In a flat batch: both the write op and the command op lose "rid".
    auto cmd = fromjson(
        "{applyOps: ["
        "  {op: 'i', ns: 'db.coll', o: {_id: 1}, rid: 10},"
        "  {op: 'c', ns: 'db.$cmd', o: {create: 'coll'}, rid: 20}"
        "]}");
    auto expected = fromjson(
        "{applyOps: ["
        "  {op: 'i', ns: 'db.coll', o: {_id: 1}},"
        "  {op: 'c', ns: 'db.$cmd', o: {create: 'coll'}}"
        "]}");

    ASSERT_BSONOBJ_EQ(removeRidFieldFromOps(cmd), expected);
}

// ---------------------------------------------------------------------------
// One level of nesting
// ---------------------------------------------------------------------------

TEST(RemoveRidFieldFromOpsTest, NestedApplyOpsMixedInnerOps) {
    // Inside a nested applyOps: both the write op and the command op lose "rid".
    // The outer nested-applyOps wrapper op also loses its own "rid".
    auto cmd = fromjson(
        "{applyOps: [{op: 'c', ns: 'db.$cmd', rid: 5, o: {applyOps: ["
        "  {op: 'i', ns: 'db.coll', o: {_id: 1}, rid: 10},"
        "  {op: 'c', ns: 'db.$cmd', o: {create: 'coll'}, rid: 20}"
        "]}}]}");
    auto expected = fromjson(
        "{applyOps: [{op: 'c', ns: 'db.$cmd', o: {applyOps: ["
        "  {op: 'i', ns: 'db.coll', o: {_id: 1}},"
        "  {op: 'c', ns: 'db.$cmd', o: {create: 'coll'}}"
        "]}}]}");

    ASSERT_BSONOBJ_EQ(removeRidFieldFromOps(cmd), expected);
}

// ---------------------------------------------------------------------------
// Two levels of nesting
// ---------------------------------------------------------------------------

TEST(RemoveRidFieldFromOpsTest, TwoLevelNestedApplyOpsRidStrippedAtEveryLevel) {
    // Level 1: insert with "rid".
    // Level 2 (nested applyOps): delete with "rid".
    // Level 3 (doubly nested applyOps): update with "rid".
    // All three "rid" fields must be removed.
    auto cmd = fromjson(
        "{applyOps: ["
        "  {op: 'i', ns: 'db.coll', o: {_id: 1}, rid: 100},"
        "  {op: 'c', ns: 'db.$cmd', o: {applyOps: ["
        "    {op: 'd', ns: 'db.coll', o: {_id: 2}, rid: 200},"
        "    {op: 'c', ns: 'db.$cmd', o: {applyOps: ["
        "      {op: 'u', ns: 'db.coll', o: {$set: {v: 3}}, o2: {_id: 3}, rid: 300}"
        "    ]}}"
        "  ]}}"
        "]}");
    auto expected = fromjson(
        "{applyOps: ["
        "  {op: 'i', ns: 'db.coll', o: {_id: 1}},"
        "  {op: 'c', ns: 'db.$cmd', o: {applyOps: ["
        "    {op: 'd', ns: 'db.coll', o: {_id: 2}},"
        "    {op: 'c', ns: 'db.$cmd', o: {applyOps: ["
        "      {op: 'u', ns: 'db.coll', o: {$set: {v: 3}}, o2: {_id: 3}}"
        "    ]}}"
        "  ]}}"
        "]}");

    ASSERT_BSONOBJ_EQ(removeRidFieldFromOps(cmd), expected);
}

// ---------------------------------------------------------------------------
// Extra top-level fields (e.g. preCondition) must be preserved
// ---------------------------------------------------------------------------

TEST(RemoveRidFieldFromOpsTest, TopLevelExtraFieldsArePreservedWhileRidIsStripped) {
    // A top-level applyOps command that carries a extra fields alongside
    // the ops. The 'rid' on the insert must be stripped, but the extra fields must
    // be passed through unchanged.
    auto cmd = fromjson(
        "{applyOps: [{op: 'i', ns: 'db.coll', o: {_id: 1}, rid: 42}],"
        " preCondition: [{ns: 'db.coll', q: {_id: 5}, res: {x: 19}}]}");
    auto expected = fromjson(
        "{applyOps: [{op: 'i', ns: 'db.coll', o: {_id: 1}}],"
        " preCondition: [{ns: 'db.coll', q: {_id: 5}, res: {x: 19}}]}");

    ASSERT_BSONOBJ_EQ(removeRidFieldFromOps(cmd), expected);
}

TEST(RemoveRidFieldFromOpsTest, NestedApplyOpsExtraFieldsArePreservedWhileRidIsStripped) {
    // A nested applyOps whose 'o' object contains both an ops array and extra
    // fields. The inner 'rid' must be stripped and the extra fields
    // must be preserved at every level.
    auto cmd = fromjson(
        "{applyOps: [{op: 'c', ns: 'db.$cmd', o: {"
        "  applyOps: [{op: 'd', ns: 'db.coll', o: {_id: 2}, rid: 99}],"
        "  preCondition: []}}],"
        " preCondition: [{ns: 'db.coll', q: {_id: 5}, res: {x: 19}}]}");
    auto expected = fromjson(
        "{applyOps: [{op: 'c', ns: 'db.$cmd', o: {"
        "  applyOps: [{op: 'd', ns: 'db.coll', o: {_id: 2}}],"
        "  preCondition: []}}],"
        " preCondition: [{ns: 'db.coll', q: {_id: 5}, res: {x: 19}}]}");

    ASSERT_BSONOBJ_EQ(removeRidFieldFromOps(cmd), expected);
}

class ApplyOpsStorageOptionsTest : public CatalogTestFixture {};

TEST_F(ApplyOpsStorageOptionsTest, DuplicateCreateStorageOptionFieldsAreAllValidated) {
    auto opCtx = operationContext();
    DBDirectClient client(opCtx);

    const BSONObj allowed = BSON("wiredTiger" << BSON("configString" << "block_compressor=zstd"));
    const BSONObj disallowed = BSON("wiredTiger" << BSON("configString" << "dictionary=10"));

    const auto dbName =
        NamespaceString::createNamespaceString_forTest("unittests.collection").dbName();
    auto runCreate = [&](const BSONObj& createObj) {
        BSONObj cmd = BSON("applyOps" << BSON_ARRAY(
                               BSON("op" << "c" << "ns" << "unittests.$cmd" << "o" << createObj)));
        BSONObj result;
        ASSERT_FALSE(client.runCommand(dbName, cmd, result)) << result;
        ASSERT_EQ(result.getIntField("code"), ErrorCodes::IllegalOperation) << result;
    };

    {
        BSONObjBuilder b;
        b.append("create", "dupStorageEngine");
        b.append("storageEngine", allowed);
        b.append("storageEngine", disallowed);
        runCreate(b.obj());
    }
    {
        BSONObjBuilder b;
        b.append("create", "dupIndexOptionDefaults");
        b.append("indexOptionDefaults", BSON("storageEngine" << allowed));
        b.append("indexOptionDefaults", BSON("storageEngine" << disallowed));
        runCreate(b.obj());
    }
    {
        BSONObjBuilder b;
        b.append("create", "dupIdIndex");
        b.append("idIndex", BSON("storageEngine" << allowed));
        b.append("idIndex", BSON("storageEngine" << disallowed));
        runCreate(b.obj());
    }
    {
        BSONObjBuilder idIndex;
        idIndex.append("storageEngine", allowed);
        idIndex.append("storageEngine", disallowed);
        runCreate(BSON("create" << "dupNestedIdIndexStorageEngine" << "idIndex" << idIndex.obj()));
    }
}

}  // namespace
}  // namespace repl
}  // namespace mongo
