#include "api_test/private_api_test.h"
#include "catalog/catalog.h"
#include "catalog/catalog_entry/table_catalog_entry.h"
#include "common/types/date_t.h"
#include "common/types/types.h"
#include "storage/storage_manager.h"
#include "storage/table/rel_table.h"
#include "storage/table/rel_table_data.h"
#include "storage/table/table.h"
#include "transaction/transaction.h"
#include <format>

namespace lbug {

using common::Date;
using common::date_t;
using common::nodeID_t;
using common::offset_t;
namespace testing {

class RelDeleteTest : public PrivateApiTest {
    void SetUp() override {
        PrivateApiTest::SetUp();
        conn->query("BEGIN TRANSACTION");
    }

public:
    // doesn't actually delete the node itself
    void detachDeleteNode(std::string_view nodeTable, std::string_view relTable, int64_t nodeID);
};

void RelDeleteTest::detachDeleteNode(std::string_view nodeTable, std::string_view relTable,
    int64_t idOfNode) {
    auto* catalog = database->getCatalog();
    auto transaction = transaction::Transaction::Get(*conn->getClientContext());
    const auto& knowsTableEntry = catalog->getTableCatalogEntry(transaction, std::string{relTable})
                                      ->constCast<catalog::RelGroupCatalogEntry>();
    auto& knowsTable = storage::StorageManager::Get(*conn->getClientContext())
                           ->getTable(knowsTableEntry.getRelEntryInfos()[0].oid)
                           ->cast<storage::RelTable>();

    // get internal id of node
    common::internalID_t nodeID;
    {
        auto result = conn->query(
            std::format("match (p:{}) where p.id = {} return id(p)", nodeTable, idOfNode));
        ASSERT_EQ(1, result->getNumColumns());
        ASSERT_EQ(1, result->getNumTuples());
        nodeID = result->getNext()->getValue(0)->getValue<common::internalID_t>();
    }

    // init delete state
    const auto srcSharedState = std::make_shared<common::DataChunkState>();
    const auto tempSharedState = std::make_shared<common::DataChunkState>();
    auto srcNodeIDVector =
        std::make_unique<common::ValueVector>(common::LogicalType::INTERNAL_ID());
    auto dstNodeIDVector =
        std::make_unique<common::ValueVector>(common::LogicalType::INTERNAL_ID());
    auto relIDVector = std::make_unique<common::ValueVector>(common::LogicalType::INTERNAL_ID());
    srcNodeIDVector->setState(srcSharedState);
    dstNodeIDVector->setState(tempSharedState);
    relIDVector->setState(tempSharedState);
    srcSharedState->getSelVectorUnsafe().setSelSize(1);
    srcNodeIDVector->setValue(0, nodeID);
    auto detachDeleteState = std::make_unique<storage::RelTableDeleteState>(*srcNodeIDVector,
        *dstNodeIDVector, *relIDVector);

    // perform delete
    detachDeleteState->detachDeleteDirection = common::RelDataDirection::FWD;
    knowsTable.detachDelete(transaction, detachDeleteState.get());
}

// Delete all edges attached to a node without deleting the node
TEST_F(RelDeleteTest, RelDetachDeleteKnows) {
    {
        auto result =
            conn->query("match (a:person)-[:knows]->(:person) where a.id = 3 return count(*)");
        ASSERT_EQ(1, result->getNumColumns());
        ASSERT_EQ(1, result->getNumTuples());
        ASSERT_EQ(3, result->getNext()->getValue(0)->getValue<int64_t>());
    }

    detachDeleteNode("person", "knows", 3);

    // check to see if outgoing edges were deleted
    {
        auto result =
            conn->query("match (a:person)-[:knows]->(:person) where a.id = 3 return count(*)");
        ASSERT_EQ(1, result->getNumColumns());
        ASSERT_EQ(1, result->getNumTuples());
        EXPECT_EQ(0, result->getNext()->getValue(0)->getValue<int64_t>());
    }

    // check to see if incoming edges were not deleted
    {
        auto result = conn->query(
            "match (a:person)-[:knows]->(b:person) where b.id = 3 return a.id order by a.id asc");
        ASSERT_EQ(1, result->getNumColumns());
        ASSERT_EQ(3, result->getNumTuples());
        EXPECT_EQ(0, result->getNext()->getValue(0)->getValue<int64_t>());
        EXPECT_EQ(2, result->getNext()->getValue(0)->getValue<int64_t>());
        EXPECT_EQ(5, result->getNext()->getValue(0)->getValue<int64_t>());
    }
}

TEST_F(RelDeleteTest, RelDetachDeleteStudyAt) {
    {
        auto result = conn->query(
            "match (a:person)-[:studyAt]->(b:organisation) return a.id, b.id order by a.id asc");
        ASSERT_EQ(2, result->getNumColumns());
        ASSERT_EQ(3, result->getNumTuples());

        auto tup = result->getNext();
        EXPECT_EQ(0, tup->getValue(0)->getValue<int64_t>());
        EXPECT_EQ(1, tup->getValue(1)->getValue<int64_t>());

        tup = result->getNext();
        EXPECT_EQ(2, tup->getValue(0)->getValue<int64_t>());
        EXPECT_EQ(1, tup->getValue(1)->getValue<int64_t>());

        tup = result->getNext();
        EXPECT_EQ(8, tup->getValue(0)->getValue<int64_t>());
        EXPECT_EQ(1, tup->getValue(1)->getValue<int64_t>());
    }

    detachDeleteNode("person", "studyAt", 8);

    {
        auto result = conn->query(
            "match (a:person)-[:studyAt]->(b:organisation) return a.id, b.id order by a.id asc");
        ASSERT_EQ(2, result->getNumColumns());
        ASSERT_EQ(2, result->getNumTuples());

        auto tup = result->getNext();
        EXPECT_EQ(0, tup->getValue(0)->getValue<int64_t>());
        EXPECT_EQ(1, tup->getValue(1)->getValue<int64_t>());

        tup = result->getNext();
        EXPECT_EQ(2, tup->getValue(0)->getValue<int64_t>());
        EXPECT_EQ(1, tup->getValue(1)->getValue<int64_t>());
    }
}

class RelRowLookupTest : public PrivateApiTest {};

// A committed rel deleted after its nodes' rel lists were cached stays in the cache, so a later
// lookup in the same transaction must re-check that the row is still visible. Cypher can't tell:
// executors ignore whether the update found its row. Passes on a build without the cache, whose
// scan skips deleted rows; fails if the cache's visibility check is removed.
TEST_F(RelRowLookupTest, UpdateMissesRelDeletedAfterListsWereCached) {
    ASSERT_TRUE(conn->query("CREATE NODE TABLE P(id INT64, PRIMARY KEY(id))")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE REL TABLE K(FROM P TO P, since INT64)")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:P {id: 1}), (:P {id: 2})")->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (a:P {id: 1}), (b:P {id: 2}) UNWIND range(1, 3000) AS i "
                            "CREATE (a)-[:K {since: i}]->(b)")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION")->isSuccess());
    // Updating every rel caches both nodes' lists.
    ASSERT_TRUE(conn->query("MATCH (:P {id: 1})-[r:K]->(:P {id: 2}) SET r.since = 0")->isSuccess());
    auto result =
        conn->query("MATCH (a:P {id: 1})-[r:K]->(b:P {id: 2}) RETURN id(a), id(b), id(r) LIMIT 1");
    ASSERT_EQ(1, result->getNumTuples());
    const auto tuple = result->getNext();

    const auto transaction = transaction::Transaction::Get(*conn->getClientContext());
    const auto& relGroupEntry = database->getCatalog()
                                    ->getTableCatalogEntry(transaction, "K")
                                    ->constCast<catalog::RelGroupCatalogEntry>();
    auto& relTable = storage::StorageManager::Get(*conn->getClientContext())
                         ->getTable(relGroupEntry.getRelEntryInfos()[0].oid)
                         ->cast<storage::RelTable>();
    const auto state = std::make_shared<common::DataChunkState>();
    state->getSelVectorUnsafe().setSelSize(1);
    common::ValueVector srcNodeIDVector(common::LogicalType::INTERNAL_ID());
    common::ValueVector dstNodeIDVector(common::LogicalType::INTERNAL_ID());
    common::ValueVector relIDVector(common::LogicalType::INTERNAL_ID());
    common::ValueVector propertyVector(common::LogicalType::INT64());
    for (auto* vector : {&srcNodeIDVector, &dstNodeIDVector, &relIDVector, &propertyVector}) {
        vector->setState(state);
    }
    srcNodeIDVector.setValue(0, tuple->getValue(0)->getValue<common::internalID_t>());
    dstNodeIDVector.setValue(0, tuple->getValue(1)->getValue<common::internalID_t>());
    relIDVector.setValue(0, tuple->getValue(2)->getValue<common::internalID_t>());
    propertyVector.setValue<int64_t>(0, 7);

    storage::RelTableDeleteState deleteState{srcNodeIDVector, dstNodeIDVector, relIDVector};
    ASSERT_TRUE(relTable.delete_(transaction, deleteState));
    const auto columnID = relGroupEntry.getColumnID("since");
    EXPECT_FALSE(relTable.getDirectedTableData(common::RelDataDirection::FWD)
                     ->update(transaction, srcNodeIDVector, relIDVector, columnID, propertyVector));
    EXPECT_FALSE(relTable.getDirectedTableData(common::RelDataDirection::BWD)
                     ->update(transaction, dstNodeIDVector, relIDVector, columnID, propertyVector));
    ASSERT_TRUE(conn->query("COMMIT")->isSuccess());
}

} // namespace testing
} // namespace lbug
