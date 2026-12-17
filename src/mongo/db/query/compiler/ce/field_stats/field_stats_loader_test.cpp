// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/ce/field_stats/field_stats_loader.h"

#include "mongo/db/query/compiler/ce/field_stats/field_stats.h"
#include "mongo/db/shard_role/shard_catalog/catalog_test_fixture.h"

namespace mongo::ce {
namespace {

class FieldStatsLoaderTest : public CatalogTestFixture {
protected:
    const NamespaceString _sourceNss =
        NamespaceString::createNamespaceString_forTest("TestDB", "TestColl");
    const NamespaceString _statsNss = NamespaceString::createNamespaceString_forTest(
        "TestDB", NamespaceString::kStatsFieldStatsCollectionName);

    void setUp() override {
        CatalogTestFixture::setUp();
        ASSERT_OK(storageInterface()->createCollection(operationContext(), _sourceNss, {}));
    }

    void persist(const std::vector<BSONObj>& docs) {
        ASSERT_OK(storageInterface()->createCollection(operationContext(), _statsNss, {}));
        std::vector<InsertStatement> stmts;
        for (const auto& doc : docs) {
            stmts.emplace_back(doc);
        }
        ASSERT_OK(storageInterface()->insertDocuments(operationContext(), _statsNss, stmts));
    }

    UUID sourceUuid() const {
        return acquireCollectionMaybeLockFree(
                   operationContext(),
                   CollectionAcquisitionRequest::fromOpCtx(
                       operationContext(), _sourceNss, AcquisitionPrerequisites::kRead))
            .uuid();
    }

    static BSONObj statsDoc(const UUID& uuid, std::vector<std::string> paths) {
        return BSON("_id" << makeFieldStatsId(uuid, std::move(paths), nullptr) << "notInIndex"
                          << 1);
    }
};

TEST_F(FieldStatsLoaderTest, ReturnsOnlyThisCollectionsDocs) {
    const auto uuid = sourceUuid();
    persist(std::vector{statsDoc(uuid, {"b"}),
                        statsDoc(uuid, {"a"}),
                        statsDoc(uuid, {"a", "b"}),
                        statsDoc(UUID::gen(), {"a"})});

    auto docs = loadRawFieldStatsDocs(operationContext(), _sourceNss);
    ASSERT_OK(docs.getStatus());
    ASSERT_EQ(docs.getValue().size(), 3u);

    auto& sorted = docs.getValue();
    std::sort(sorted.begin(), sorted.end(), SimpleBSONObjComparator::kInstance.makeLessThan());
    ASSERT_BSONOBJ_EQ(sorted[0], statsDoc(uuid, {"a"}));
    ASSERT_BSONOBJ_EQ(sorted[1], statsDoc(uuid, {"a", "b"}));
    ASSERT_BSONOBJ_EQ(sorted[2], statsDoc(uuid, {"b"}));
}

TEST_F(FieldStatsLoaderTest, MissingStatsCollectionIsEmpty) {
    auto docs = loadRawFieldStatsDocs(operationContext(), _sourceNss);
    ASSERT_OK(docs.getStatus());
    ASSERT_TRUE(docs.getValue().empty());
}

TEST_F(FieldStatsLoaderTest, MissingSourceCollectionIsNamespaceNotFound) {
    auto docs = loadRawFieldStatsDocs(
        operationContext(),
        NamespaceString::createNamespaceString_forTest("TestDB", "MissingColl"));
    ASSERT_EQ(docs.getStatus().code(), ErrorCodes::NamespaceNotFound);
}

}  // namespace
}  // namespace mongo::ce
