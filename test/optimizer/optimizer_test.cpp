#include <algorithm>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "binder/expression/expression_util.h"
#include "binder/expression/property_expression.h"
#include "catalog/catalog.h"
#include "catalog/catalog_entry/index_catalog_entry.h"
#include "catalog/catalog_entry/node_table_catalog_entry.h"
#include "catalog/catalog_entry/rel_group_catalog_entry.h"
#include "common/enums/rel_direction.h"
#include "common/enums/storage_format.h"
#include "common/exception/internal.h"
#include "common/file_system/local_file_system.h"
#include "common/system_config.h"
#include "graph_test/private_graph_test.h"
#include "optimizer/remove_unnecessary_distinct_optimizer.h"
#include "planner/join_order/cost_model.h"
#include "planner/operator/extend/logical_extend.h"
#include "planner/operator/extend/logical_recursive_extend.h"
#include "planner/operator/logical_filter.h"
#include "planner/operator/logical_hash_join.h"
#include "planner/operator/logical_intersect.h"
#include "planner/operator/logical_limit.h"
#include "planner/operator/logical_order_by.h"
#include "planner/operator/logical_path_property_probe.h"
#include "planner/operator/logical_plan_util.h"
#include "planner/operator/scan/logical_count_rel_table.h"
#include "planner/operator/scan/logical_dummy_scan.h"
#include "planner/operator/scan/logical_query_primary_key_lookup.h"
#include "planner/operator/scan/logical_scan_node_table.h"
#include "planner/operator/sip/logical_semi_masker.h"
#include "storage/index/art_index.h"
#include "storage/stats/planner_stats.h"
#include "storage/storage_manager.h"
#include "storage/table/node_table.h"
#include "test_runner/test_runner.h"
#include "transaction/transaction.h"
#include <format>

namespace lbug {
namespace testing {

class OptimizerTest : public DBTest {
public:
    std::string getInputDir() override {
        return TestHelper::appendLbugRootPath("dataset/tinysnb/");
    }

    std::string getEncodedPlan(const std::string& query) {
        return planner::LogicalPlanUtil::encodeJoin(*TestRunner::getLogicalPlan(query, *conn));
    }
    std::unique_ptr<planner::LogicalPlan> getRoot(const std::string& query) {
        auto preparedStatement = conn->prepare(query);
        if (!preparedStatement->isSuccess()) {
            throw std::runtime_error("Failed to prepare optimizer test query:\n" + query +
                                     "\nError:\n" + preparedStatement->getErrorMessage());
        }
        auto cachedStatement =
            conn->getClientContext()->getCachedPreparedStatementManager().getCachedStatement(
                preparedStatement->getName());
        return std::move(cachedStatement->logicalPlan);
    }
    // Executes the query with $k bound to key and returns the plan it ran with.
    template<typename T>
    std::string executedPlan(const std::string& query, T key) {
        auto prepared = conn->prepare(query);
        auto result = conn->execute(prepared.get(), std::make_pair(std::string("k"), key));
        EXPECT_TRUE(result->isSuccess()) << result->getErrorMessage();
        auto* cached =
            conn->getClientContext()->getCachedPreparedStatementManager().getCachedStatement(
                prepared->getName());
        return planner::LogicalPlanUtil::encodeJoin(*cached->logicalPlan);
    }

    // The INT64 list [1, ..., numKeys].
    static common::Value keyList(int64_t numKeys) {
        std::vector<std::unique_ptr<common::Value>> keys;
        for (int64_t i = 1; i <= numKeys; ++i) {
            keys.push_back(std::make_unique<common::Value>(i));
        }
        return common::Value(common::LogicalType::LIST(common::LogicalType::INT64()),
            std::move(keys));
    }

    static planner::LogicalFilter* findFilter(planner::LogicalOperator* op) {
        if (op->getOperatorType() == planner::LogicalOperatorType::FILTER) {
            return op->ptrCast<planner::LogicalFilter>();
        }
        for (auto i = 0u; i < op->getNumChildren(); ++i) {
            if (auto* filter = findFilter(op->getChild(i).get())) {
                return filter;
            }
        }
        return nullptr;
    }

    // Helper to check if a specific operator type exists in the plan
    static bool hasOperatorType(planner::LogicalOperator* op, planner::LogicalOperatorType type) {
        if (op->getOperatorType() == type) {
            return true;
        }
        for (auto i = 0u; i < op->getNumChildren(); ++i) {
            if (hasOperatorType(op->getChild(i).get(), type)) {
                return true;
            }
        }
        return false;
    }

    // A node scan or a primary-key lookup join (QUERY_PRIMARY_KEY_LOOKUP) may read the property.
    static bool scansNodeProperty(planner::LogicalOperator* op, const std::string& variable,
        const std::string& property) {
        binder::expression_vector properties;
        if (op->getOperatorType() == planner::LogicalOperatorType::SCAN_NODE_TABLE) {
            properties = op->constCast<planner::LogicalScanNodeTable>().getProperties();
        } else if (op->getOperatorType() ==
                   planner::LogicalOperatorType::QUERY_PRIMARY_KEY_LOOKUP) {
            properties = op->constCast<planner::LogicalQueryPrimaryKeyLookup>().getProperties();
        }
        for (auto& expr : properties) {
            auto& scanned = expr->constCast<binder::PropertyExpression>();
            if (scanned.getRawVariableName() == variable && scanned.getPropertyName() == property) {
                return true;
            }
        }
        for (auto i = 0u; i < op->getNumChildren(); ++i) {
            if (scansNodeProperty(op->getChild(i).get(), variable, property)) {
                return true;
            }
        }
        return false;
    }
};

class StatsOptimizerTest : public EmptyDBTest {
public:
    void SetUp() override {
        EmptyDBTest::SetUp();
        createDBAndConn();
    }

    std::unique_ptr<planner::LogicalPlan> getRoot(const std::string& query) {
        auto preparedStatement = conn->prepare(query);
        if (!preparedStatement->isSuccess()) {
            throw std::runtime_error("Failed to prepare optimizer test query:\n" + query +
                                     "\nError:\n" + preparedStatement->getErrorMessage());
        }
        auto cachedStatement =
            conn->getClientContext()->getCachedPreparedStatementManager().getCachedStatement(
                preparedStatement->getName());
        return std::move(cachedStatement->logicalPlan);
    }

    static planner::LogicalFilter* getDeepestFilter(planner::LogicalOperator* op) {
        planner::LogicalFilter* result = nullptr;
        std::function<void(planner::LogicalOperator*)> visit;
        visit = [&](planner::LogicalOperator* current) {
            if (current->getOperatorType() == planner::LogicalOperatorType::FILTER) {
                result = current->ptrCast<planner::LogicalFilter>();
            }
            for (auto i = 0u; i < current->getNumChildren(); ++i) {
                visit(current->getChild(i).get());
            }
        };
        visit(op);
        return result;
    }
};

TEST_F(OptimizerTest, JoinHint) {
    // One hop
    auto q1 = "MATCH (a:person)-[e:knows]->(b:person) "
              "WHERE a.ID > 0 "
              "  AND e.date = date('1999-01-01') "
              "  AND b.ID > 2"
              "  AND a.ID + b.ID > 3 "
              "HINT a JOIN (e JOIN b) "
              "RETURN *";
    ASSERT_STREQ(getEncodedPlan(q1).c_str(),
        "Filter()HJ(a._ID){Filter()S(a)}{Filter()E(a)Filter()S(b)}");
    auto q2 = "MATCH (a:person)-[e:knows]->(b:person) "
              "WHERE a.ID > 0 "
              "  AND e.date = date('1999-01-01') "
              "  AND b.ID > 2"
              "  AND a.ID + b.ID > 3 "
              "HINT (a JOIN e) JOIN b "
              "RETURN *";
    ASSERT_STREQ(getEncodedPlan(q2).c_str(),
        "Filter()HJ(b._ID){Filter()E(b)Filter()S(a)}{Filter()S(b)}");
    // Two hop
    auto q3 = "MATCH (a:person)-[e1:knows]->(b:person)-[e2:knows]->(c:person) "
              "HINT (((b JOIN e1) JOIN e2) JOIN a) JOIN c "
              "RETURN *";
    ASSERT_STREQ(getEncodedPlan(q3).c_str(), "HJ(c._ID){HJ(a._ID){E(c)E(a)S(b)}{S(a)}}{S(c)}");
    auto q4 = "MATCH (a:person)-[e1:knows]->(b:person)-[e2:knows]->(c:person) "
              "HINT (((a JOIN e1) JOIN b) JOIN e2) JOIN c "
              "RETURN COUNT(e1.date)";
    ASSERT_STREQ(getEncodedPlan(q4).c_str(), "HJ(b._ID){E(b)S(a)}{E(c)S(b)}");
    // Cycle
    auto q5 = "MATCH (a:person)-[e1:knows]->(b:person)-[e2:knows]->(a) "
              "HINT ((a JOIN e1) JOIN b) JOIN e2 "
              "RETURN *";
    ASSERT_STREQ(getEncodedPlan(q5).c_str(),
        "HJ(a._ID,b._ID){HJ(b._ID){E(b)S(a)}{S(b)}}{E(a)S(b)}");
    auto q6 = "MATCH (a:person)-[e1:knows]->(b:person)-[e2:knows]->(c:person), "
              "      (a)-[e3:knows]->(c) "
              "HINT (((a JOIN e1) JOIN b) MULTI_JOIN e2 MULTI_JOIN e3) JOIN c "
              "RETURN *";
    ASSERT_STREQ(getEncodedPlan(q6).c_str(),
        "HJ(c._ID){I(c._ID){HJ(b._ID){E(b)S(a)}{S(b)}}{E(c)S(b)}{E(c)S(a)}}{S(c)}");
}

TEST_F(OptimizerTest, CrossJoinWithFilterWithoutPushDownTest) {
    auto q1 = "MATCH (a:person) "
              "MATCH (b:person) "
              "WHERE a.fName=b.fName AND a.gender <> b.gender "
              "RETURN a.gender;";
    ASSERT_STREQ(getEncodedPlan(q1).c_str(), "Filter()HJ(a.fName=b.fName){S(a)}{S(b)}");
    auto q2 = "MATCH (a:person) "
              "MATCH (b:person) "
              "WHERE a.fName=b.fName AND a.fName is NOT null "
              "RETURN a.fName;";
    ASSERT_STREQ(getEncodedPlan(q2).c_str(), "HJ(a.fName=b.fName){Filter()S(a)}{S(b)}");
    auto q3 = "MATCH (a:person) "
              "MATCH (b:person) "
              "WHERE a.fName=b.fName AND a.age > 1 + 2.0 "
              "RETURN a.fName;";
    ASSERT_STREQ(getEncodedPlan(q3).c_str(), "HJ(a.fName=b.fName){Filter()S(a)}{S(b)}");
}

TEST_F(OptimizerTest, CrossProductExpressionKeyBecomesHashJoin) {
    auto isHashJoinPlan = [&](const std::string& query) {
        auto plan = getRoot(query);
        auto root = plan->getLastOperator().get();
        auto hasHashJoin = hasOperatorType(root, planner::LogicalOperatorType::HASH_JOIN);
        auto hasCrossProduct = hasOperatorType(root, planner::LogicalOperatorType::CROSS_PRODUCT);
        EXPECT_NE(hasHashJoin, hasCrossProduct) << query;
        return hasHashJoin;
    };
    // A key computed from one input only.
    EXPECT_TRUE(
        isHashJoinPlan("MATCH (a:person), (b:person) WHERE b.ID = a.ID + 1 RETURN a.ID, b.ID"));
    EXPECT_TRUE(
        isHashJoinPlan("MATCH (a:person), (b:person) WHERE a.ID + 1 = b.ID RETURN a.ID, b.ID"));
    EXPECT_TRUE(
        isHashJoinPlan("MATCH (a:person), (b:person) WHERE b.ID * 2 = a.ID + 4 RETURN a.ID, b.ID"));
    EXPECT_TRUE(isHashJoinPlan("MATCH (a:person), (b:person) "
                               "WHERE lower(b.fName) = lower(a.fName) RETURN a.ID, b.ID"));
    EXPECT_TRUE(
        isHashJoinPlan("MATCH (p:person), (m:movies) WHERE p.ID + 124 = m.length RETURN p.ID"));
    // A side that reads both inputs, is random, changes state or is nested stays a filter.
    EXPECT_FALSE(isHashJoinPlan(
        "MATCH (a:person), (b:person) WHERE b.ID = a.ID + b.age - b.age RETURN a.ID, b.ID"));
    EXPECT_FALSE(isHashJoinPlan("MATCH (a:person), (b:person) "
                                "WHERE b.ID = a.ID + CAST(floor(random() * 0) AS INT64) "
                                "RETURN a.ID, b.ID"));
    ASSERT_TRUE(conn->query("CREATE SEQUENCE keySeq")->isSuccess());
    EXPECT_FALSE(isHashJoinPlan("MATCH (a:person), (b:person) "
                                "WHERE b.ID = a.ID + nextval('keySeq') * 0 RETURN a.ID, b.ID"));
    EXPECT_FALSE(isHashJoinPlan(
        "MATCH (a:person), (b:person) WHERE b.ID = a.ID + "
        "CASE WHEN a.ID >= 0 THEN nextval('keySeq') * 0 ELSE 0 END RETURN a.ID, b.ID"));
    EXPECT_FALSE(isHashJoinPlan("MATCH (a:person), (b:person) "
                                "WHERE b.ID = a.ID + CAST(setseed(a.age / 100.0) AS INT64) "
                                "RETURN a.ID"));
    EXPECT_FALSE(isHashJoinPlan("MATCH (a:person), (b:person) "
                                "WHERE b.ID = a.ID + currval(a.fName) * 0 RETURN a.ID"));
    EXPECT_FALSE(
        isHashJoinPlan("MATCH (a:person), (b:person) WHERE [b.ID] = [a.ID + 1] RETURN a.ID"));
    // The patterns themselves may plan hash joins, so check that the cross product stays.
    auto relKeyPlan =
        getRoot("MATCH (a:person)-[e:knows]-(b:person), (c:person)-[f:knows]-(d:person) "
                "WHERE e = CASE WHEN c.ID >= 0 THEN f ELSE f END RETURN a.ID");
    EXPECT_TRUE(hasOperatorType(relKeyPlan->getLastOperator().get(),
        planner::LogicalOperatorType::CROSS_PRODUCT));
}

TEST_F(OptimizerTest, DisableOptimizerTest) {
    conn->query("CALL enable_plan_optimizer=false");

    auto q1 = "MATCH (a:person)-[e]->(b) "
              "WHERE a.ID < 0 AND a.fName='Alice' "
              "RETURN a.gender;";
    {
        auto plan = getEncodedPlan(q1);
        ASSERT_TRUE(plan == "HJ(b._ID){S(b)}{E(b)Filter()Filter()S(a)}" ||
                    plan == "HJ(b._ID){E(b)Filter()Filter()S(a)}{S(b)}");
        // sanity check to see if the plan still outputs the correct result
        auto result = conn->query(q1);
        ASSERT_EQ(result->getNumTuples(), 0);
    }

    auto q2 = "MATCH (a:person)-[e:knows]->(b:person) "
              "HINT (a JOIN e) JOIN b "
              "RETURN e.date;";
    {
        ASSERT_STREQ(getEncodedPlan(q2).c_str(), "HJ(b._ID){E(b)S(a)}{S(b)}");
        auto result = conn->query(q2);
        ASSERT_EQ(result->getNumTuples(), 14);
    }

    conn->query("CALL enable_plan_optimizer=true");
    {
        ASSERT_STREQ(getEncodedPlan(q2).c_str(), "E(b)S(a)");
        auto result = conn->query(q2);
        ASSERT_EQ(result->getNumTuples(), 14);
    }
}

TEST_F(OptimizerTest, FilterPushDownTest) {
    auto q1 = "MATCH (a:person)-[e]->(b) "
              "WHERE a.ID < 0 AND a.fName='Alice' "
              "RETURN a.gender;";
    ASSERT_STREQ(getEncodedPlan(q1).c_str(), "E(b)Filter()Filter()S(a)");
}

TEST_F(OptimizerTest, GroupKeyPredicatePushDownEliminatesCrossProduct) {
    auto query = "MATCH (a:person) "
                 "WITH a.ID AS entity_id, COUNT(a.ID) AS metric_0 "
                 "MATCH (b:person) "
                 "WITH entity_id, metric_0, b.ID AS metric_1_entity_id, AVG(b.ID) AS metric_1 "
                 "WHERE metric_1_entity_id = entity_id "
                 "RETURN entity_id, metric_0, metric_1 ORDER BY entity_id";
    auto explicitJoinQuery =
        "MATCH (a:person) "
        "WITH a.ID AS entity_id, COUNT(a.ID) AS metric_0 "
        "MATCH (b:person) WHERE b.ID = entity_id "
        "WITH entity_id, metric_0, b.ID AS metric_1_entity_id, AVG(b.ID) AS metric_1 "
        "RETURN entity_id, metric_0, metric_1 ORDER BY entity_id";

    auto plan = getRoot(query);
    ASSERT_FALSE(hasOperatorType(plan->getLastOperator().get(),
        planner::LogicalOperatorType::CROSS_PRODUCT));
    ASSERT_TRUE(
        hasOperatorType(plan->getLastOperator().get(), planner::LogicalOperatorType::HASH_JOIN));

    auto result = conn->query(query);
    auto expected = conn->query(explicitJoinQuery);
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_TRUE(expected->isSuccess()) << expected->getErrorMessage();
    ASSERT_EQ(TestHelper::convertResultToString(*result),
        TestHelper::convertResultToString(*expected));
}

TEST_F(OptimizerTest, GroupKeyPredicatePushDownThroughOptionalMatch) {
    auto query = "MATCH (a:person) "
                 "OPTIONAL MATCH (a)-[:knows]->(aFriend:person) "
                 "WITH a.ID AS entity_id, COUNT(aFriend.ID) AS metric_0 "
                 "MATCH (b:person) "
                 "OPTIONAL MATCH (b)-[:knows]->(bFriend:person) "
                 "WITH entity_id, metric_0, b.ID AS metric_1_entity_id, AVG(b.age) AS metric_1 "
                 "WHERE metric_1_entity_id = entity_id "
                 "RETURN entity_id, metric_0, metric_1 ORDER BY entity_id";
    auto explicitJoinQuery =
        "MATCH (a:person) "
        "OPTIONAL MATCH (a)-[:knows]->(aFriend:person) "
        "WITH a.ID AS entity_id, COUNT(aFriend.ID) AS metric_0 "
        "MATCH (b:person) WHERE b.ID = entity_id "
        "OPTIONAL MATCH (b)-[:knows]->(bFriend:person) "
        "WITH entity_id, metric_0, b.ID AS metric_1_entity_id, AVG(b.age) AS metric_1 "
        "RETURN entity_id, metric_0, metric_1 ORDER BY entity_id";

    auto plan = getRoot(query);
    ASSERT_FALSE(hasOperatorType(plan->getLastOperator().get(),
        planner::LogicalOperatorType::CROSS_PRODUCT));

    auto result = conn->query(query);
    auto expected = conn->query(explicitJoinQuery);
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_TRUE(expected->isSuccess()) << expected->getErrorMessage();
    ASSERT_EQ(TestHelper::convertResultToString(*result),
        TestHelper::convertResultToString(*expected));
}

TEST_F(OptimizerTest, GroupKeyPredicatePushDownKeepsAggregatePredicate) {
    auto query = "MATCH (a:person) "
                 "WITH a.ID AS entity_id, COUNT(a.ID) AS metric_0 "
                 "MATCH (b:person) "
                 "WITH entity_id, metric_0, b.ID AS metric_1_entity_id, AVG(b.ID) AS metric_1 "
                 "WHERE metric_1_entity_id = entity_id AND metric_1 > 3 "
                 "RETURN entity_id, metric_0, metric_1 ORDER BY entity_id";
    auto explicitJoinQuery =
        "MATCH (a:person) "
        "WITH a.ID AS entity_id, COUNT(a.ID) AS metric_0 "
        "MATCH (b:person) WHERE b.ID = entity_id "
        "WITH entity_id, metric_0, b.ID AS metric_1_entity_id, AVG(b.ID) AS metric_1 "
        "WHERE metric_1 > 3 "
        "RETURN entity_id, metric_0, metric_1 ORDER BY entity_id";

    auto plan = getRoot(query);
    ASSERT_FALSE(hasOperatorType(plan->getLastOperator().get(),
        planner::LogicalOperatorType::CROSS_PRODUCT));
    ASSERT_TRUE(
        hasOperatorType(plan->getLastOperator().get(), planner::LogicalOperatorType::FILTER));

    auto result = conn->query(query);
    auto expected = conn->query(explicitJoinQuery);
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_TRUE(expected->isSuccess()) << expected->getErrorMessage();
    ASSERT_EQ(TestHelper::convertResultToString(*result),
        TestHelper::convertResultToString(*expected));
}

TEST_F(OptimizerTest, GroupKeyPredicateThatChangesStateStaysAboveAggregate) {
    auto filterAboveAggregate = [&](const std::string& predicate) {
        auto plan = getRoot("MATCH (a:person) WITH a.gender AS g, count(*) AS c WHERE " +
                            predicate + " RETURN g, c");
        auto filter = findFilter(plan->getLastOperator().get());
        EXPECT_NE(filter, nullptr) << predicate;
        return filter != nullptr &&
               hasOperatorType(filter, planner::LogicalOperatorType::AGGREGATE) &&
               !hasOperatorType(filter->getChild(0).get(), planner::LogicalOperatorType::FILTER);
    };
    ASSERT_TRUE(conn->query("CREATE SEQUENCE keySeq")->isSuccess());
    EXPECT_FALSE(filterAboveAggregate("g = 1"));
    EXPECT_TRUE(filterAboveAggregate("nextval('keySeq') = 1"));
    EXPECT_TRUE(filterAboveAggregate("setval('keySeq', g) = g"));
    EXPECT_TRUE(filterAboveAggregate("setseed(g / 10.0) IS NULL"));
    EXPECT_TRUE(filterAboveAggregate("currval(CAST(g AS STRING)) = 1"));
    EXPECT_TRUE(filterAboveAggregate("g = 1 AND nextval('keySeq') = 1"));
    EXPECT_TRUE(filterAboveAggregate("g = 1 AND random() < 0.5"));
    EXPECT_TRUE(filterAboveAggregate("g = 1 AND any(x IN [1] WHERE nextval('keySeq') > 0)"));
}

static void collectOperators(planner::LogicalOperator* op, planner::LogicalOperatorType type,
    std::vector<planner::LogicalOperator*>& result) {
    if (op->getOperatorType() == type) {
        result.push_back(op);
    }
    for (auto i = 0u; i < op->getNumChildren(); ++i) {
        collectOperators(op->getChild(i).get(), type, result);
    }
}

static int64_t getCount(main::QueryResult& result) {
    EXPECT_TRUE(result.isSuccess()) << result.getErrorMessage();
    EXPECT_TRUE(result.hasNext());
    return result.getNext()->getValue(0)->getValue<int64_t>();
}

TEST_F(OptimizerTest, IntersectBuildSideMasksProbeScan) {
    using planner::LogicalOperatorType;
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE MaskPerson(id INT64, PRIMARY KEY(id));"
                    "CREATE NODE TABLE MaskPost(id INT64, PRIMARY KEY(id));"
                    "CREATE NODE TABLE MaskComment(id INT64, PRIMARY KEY(id));"
                    "CREATE NODE TABLE MaskTag(id INT64, PRIMARY KEY(id));"
                    "CREATE REL TABLE MaskPostCreator(FROM MaskPost TO MaskPerson, MANY_ONE);"
                    "CREATE REL TABLE MaskCommentCreator(FROM MaskComment TO MaskPerson, MANY_ONE);"
                    "CREATE REL TABLE MaskReplyOf(FROM MaskComment TO MaskPost, MANY_ONE);"
                    "CREATE REL TABLE MaskHasTag(FROM MaskPost TO MaskTag);"
                    "UNWIND range(0, 9) AS i CREATE (:MaskPerson {id: i});"
                    "UNWIND range(0, 999) AS i CREATE (:MaskPost {id: i});"
                    "UNWIND range(0, 499) AS i CREATE (:MaskComment {id: i});"
                    "UNWIND range(0, 9) AS i CREATE (:MaskTag {id: i});")
            ->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (p:MaskPost), (a:MaskPerson) WHERE a.id = p.id % 10 "
                            "CREATE (p)-[:MaskPostCreator]->(a);"
                            "MATCH (c:MaskComment), (a:MaskPerson) WHERE a.id = c.id % 7 "
                            "CREATE (c)-[:MaskCommentCreator]->(a);"
                            "MATCH (c:MaskComment), (p:MaskPost) WHERE c.id < 300 AND "
                            "p.id = (c.id % 50) * 20 + c.id % 3 CREATE (c)-[:MaskReplyOf]->(p);"
                            "MATCH (p:MaskPost), (t:MaskTag) WHERE t.id = p.id % 10 "
                            "CREATE (p)-[:MaskHasTag]->(t);")
                    ->isSuccess());
    const std::string pattern =
        "MATCH (c:MaskComment)-[hc:MaskCommentCreator]->(creator:MaskPerson), "
        "(c)-[r:MaskReplyOf]->(post:MaskPost)-[phc:MaskPostCreator]->(creator) ";
    const std::string intersectHint =
        "(((post JOIN phc) JOIN creator) MULTI_JOIN hc MULTI_JOIN r) JOIN c";
    // The probe side scans 1000 posts against 10 creators, which prohibits probe-to-build SIP.
    // The MaskReplyOf build side, which holds the 150 posts with replies, masks the post scan.
    const auto query = pattern + "HINT " + intersectHint + " RETURN COUNT(*)";
    auto plan = TestRunner::getLogicalPlan(query, *conn);
    std::vector<planner::LogicalOperator*> maskers;
    collectOperators(plan->getLastOperator().get(), LogicalOperatorType::SEMI_MASKER, maskers);
    ASSERT_EQ(maskers.size(), 1u);
    auto& masker = maskers[0]->constCast<planner::LogicalSemiMasker>();
    ASSERT_EQ(masker.getTargetOperators().size(), 1u);
    auto& scan = masker.getTargetOperators()[0]->constCast<planner::LogicalScanNodeTable>();
    EXPECT_EQ(scan.getNodeID()->getUniqueName(), masker.getKey()->getUniqueName());
    EXPECT_EQ(masker.getKey()->toString(), "post._ID");
    // The mapper drops a semi masker whose target scan is not mapped yet.
    EXPECT_NE(conn->query("EXPLAIN " + query)->toString().find("SEMI_MASKER"), std::string::npos);

    // Each execution builds a fresh mask: a reply added between executions is counted.
    auto prepared = conn->prepare(query);
    ASSERT_TRUE(prepared->isSuccess()) << prepared->getErrorMessage();
    EXPECT_EQ(getCount(*conn->execute(prepared.get())), 45);
    ASSERT_TRUE(conn->query("MATCH (c:MaskComment {id: 499}), (p:MaskPost {id: 12}) "
                            "CREATE (c)-[:MaskReplyOf]->(p)")
                    ->isSuccess());
    EXPECT_EQ(getCount(*conn->execute(prepared.get())), 46);

    // An outer join on post that already masks the post scan keeps its more selective mask: a
    // scan holds one mask, so the intersect adds none.
    const auto taggedQuery = "MATCH (t:MaskTag)<-[ht:MaskHasTag]-(post:MaskPost), " +
                             pattern.substr(6) + "WHERE t.id = 2 HINT (" + intersectHint +
                             ") JOIN (ht JOIN t) RETURN COUNT(*)";
    auto taggedPlan = TestRunner::getLogicalPlan(taggedQuery, *conn);
    std::vector<planner::LogicalOperator*> intersects;
    collectOperators(taggedPlan->getLastOperator().get(), LogicalOperatorType::INTERSECT,
        intersects);
    ASSERT_EQ(intersects.size(), 1u);
    for (auto i = 1u; i < intersects[0]->getNumChildren(); ++i) {
        std::vector<planner::LogicalOperator*> buildMaskers;
        collectOperators(intersects[0]->getChild(i).get(), LogicalOperatorType::SEMI_MASKER,
            buildMaskers);
        EXPECT_TRUE(buildMaskers.empty());
    }
    std::vector<planner::LogicalOperator*> taggedMaskers;
    collectOperators(taggedPlan->getLastOperator().get(), LogicalOperatorType::SEMI_MASKER,
        taggedMaskers);
    EXPECT_EQ(taggedMaskers.size(), 1u);
    EXPECT_EQ(getCount(*conn->query(taggedQuery)), 16);
}

// A rel scan drops the neighbours that the mask of their table does not hold. With a
// multi-label neighbour the scan holds one mask per label.
TEST_F(OptimizerTest, RelScanFiltersNeighboursByMask) {
    for (auto stmt : {
             "CREATE NODE TABLE NbrPerson(id INT64, PRIMARY KEY(id));",
             "CREATE NODE TABLE NbrPost(id INT64, d INT64, PRIMARY KEY(id));",
             "CREATE NODE TABLE NbrComment(id INT64, d INT64, PRIMARY KEY(id));",
             "CREATE REL TABLE NbrPostBy(FROM NbrPost TO NbrPerson);",
             "CREATE REL TABLE NbrCommentBy(FROM NbrComment TO NbrPerson);",
             "UNWIND range(0, 99) AS i CREATE (:NbrPerson {id: i});",
             "UNWIND range(0, 1999) AS i CREATE (:NbrPost {id: i, d: i % 10});",
             "UNWIND range(0, 2999) AS i CREATE (:NbrComment {id: i, d: i % 7});",
             "MATCH (m:NbrPost), (p:NbrPerson) WHERE p.id = m.id % 100 "
             "CREATE (m)-[:NbrPostBy]->(p);",
             "MATCH (m:NbrComment), (p:NbrPerson) WHERE p.id = (m.id * 7) % 100 "
             "CREATE (m)-[:NbrCommentBy]->(p);",
         }) {
        auto result = conn->query(stmt);
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    }
    const std::string start = "MATCH (p:NbrPerson) WHERE p.id < 20 WITH DISTINCT p ";
    const std::pair<std::string, std::string> cases[] = {
        {start + "MATCH (p)<-[:NbrPostBy]-(m:NbrPost) WHERE m.d < 3 RETURN count(*), sum(m.id)",
            "120|114720"},
        {start + "MATCH (p)<-[:NbrPostBy|:NbrCommentBy]-(m:NbrPost:NbrComment) WHERE m.d < 3 "
                 "RETURN count(*), sum(m.id)",
            "373|489256"},
    };
    for (const auto& [query, expected] : cases) {
        auto plan = TestRunner::getLogicalPlan(query, *conn);
        std::vector<planner::LogicalOperator*> maskers;
        collectOperators(plan->getLastOperator().get(), planner::LogicalOperatorType::SEMI_MASKER,
            maskers);
        EXPECT_TRUE(std::ranges::any_of(maskers, [](planner::LogicalOperator* masker) {
            return masker->constCast<planner::LogicalSemiMasker>().getTargetType() ==
                   planner::SemiMaskTargetType::EXTEND_NBR_NODE;
        })) << query;
        for (auto enableSemiMask : {"true", "false"}) {
            ASSERT_TRUE(
                conn->query(std::string("CALL enable_semi_mask=") + enableSemiMask)->isSuccess());
            auto result = conn->query(query);
            ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
            EXPECT_EQ(TestHelper::convertResultToString(*result),
                std::vector<std::string>{expected})
                << query << " with enable_semi_mask=" << enableSemiMask;
        }
        ASSERT_TRUE(conn->query("CALL enable_semi_mask=true")->isSuccess());
    }
}

// A prepared statement keeps its physical plan, and with it the semi masks, which were created
// for the tables as they were then.
TEST_F(OptimizerTest, CachedPlanMasksNodesAddedAfterIt) {
    for (auto stmt : {
             "CREATE NODE TABLE GrowPerson(id INT64, name STRING, PRIMARY KEY(id));",
             "CREATE NODE TABLE GrowPost(id INT64, d INT64, PRIMARY KEY(id));",
             "CREATE REL TABLE GrowPostBy(FROM GrowPost TO GrowPerson);",
             // These 65,535 nodes take the offsets up to 65,534. The first node added later
             // takes the last offset of a chunk of a bitmap mask, and the others start the
             // next chunk.
             "UNWIND range(0, 65534) AS i CREATE (:GrowPerson {id: i, name: 'n' + cast(i AS "
             "STRING)});",
             "UNWIND range(0, 65534) AS i CREATE (:GrowPost {id: i, d: i % 10});",
             "MATCH (m:GrowPost), (p:GrowPerson) WHERE m.id < 2000 AND p.id = m.id * 30 "
             "CREATE (m)-[:GrowPostBy]->(p);",
         }) {
        auto result = conn->query(stmt);
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    }
    const std::string query = "MATCH (m:GrowPost)-[:GrowPostBy]->(p:GrowPerson) WHERE m.d = 0 "
                              "RETURN count(*), sum(p.id), min(p.name)";
    auto plan = TestRunner::getLogicalPlan(query, *conn);
    std::vector<planner::LogicalOperator*> maskers;
    collectOperators(plan->getLastOperator().get(), planner::LogicalOperatorType::SEMI_MASKER,
        maskers);
    ASSERT_TRUE(std::ranges::any_of(maskers, [](planner::LogicalOperator* masker) {
        return masker->constCast<planner::LogicalSemiMasker>().getTargetType() ==
               planner::SemiMaskTargetType::SCAN_NODE;
    }));
    auto prepared = conn->prepare(query);
    ASSERT_TRUE(prepared->isSuccess()) << prepared->getErrorMessage();
    auto result = conn->execute(prepared.get());
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    EXPECT_EQ(TestHelper::convertResultToString(*result),
        std::vector<std::string>{"200|5970000|n0"});
    for (auto stmt : {
             "UNWIND range(100000, 100004) AS i CREATE (:GrowPerson {id: i, name: 'added'});",
             "UNWIND range(100000, 100004) AS i CREATE (:GrowPost {id: i, d: 0});",
             "MATCH (m:GrowPost), (p:GrowPerson) WHERE m.id >= 100000 AND p.id = m.id "
             "CREATE (m)-[:GrowPostBy]->(p);",
         }) {
        result = conn->query(stmt);
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    }
    result = conn->execute(prepared.get());
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    EXPECT_EQ(TestHelper::convertResultToString(*result),
        std::vector<std::string>{"205|6470010|added"});
}

// LDBC IC14's reply-to-comment leg. Joining pa's comments with pb's comments on pb before the
// reply edge builds their cross product for every pair; the leg has to intersect instead.
TEST_F(OptimizerTest, CorrelatedReplyLegIntersects) {
    ASSERT_TRUE(conn->query("CREATE NODE TABLE XPerson(id INT64, PRIMARY KEY(id));"
                            "CREATE NODE TABLE XComment(id INT64, PRIMARY KEY(id));"
                            "CREATE REL TABLE XHasCreator(FROM XComment TO XPerson, MANY_ONE);"
                            "CREATE REL TABLE XReplyOf(FROM XComment TO XComment, MANY_ONE);"
                            "UNWIND range(0, 999) AS i CREATE (:XPerson {id: i});"
                            "UNWIND range(0, 19999) AS i CREATE (:XComment {id: i});")
                    ->isSuccess());
    // Person p writes comments p, p + 1000, ..., p + 19000. The ten from p + 10000 on reply to a
    // comment of person p + 1.
    ASSERT_TRUE(conn->query("UNWIND range(0, 19999) AS i "
                            "MATCH (c:XComment {id: i}), (p:XPerson {id: i % 1000}) "
                            "CREATE (c)-[:XHasCreator]->(p);"
                            "UNWIND range(10000, 19999) AS i "
                            "MATCH (c:XComment {id: i}), (r:XComment {id: i - 9999}) "
                            "CREATE (c)-[:XReplyOf]->(r);")
                    ->isSuccess());
    const auto query = "UNWIND [[1, 2], [5, 9]] AS pair "
                       "MATCH (pa:XPerson) WHERE pa.id = pair[1] "
                       "MATCH (pb:XPerson) WHERE pb.id = pair[2] "
                       "OPTIONAL MATCH (pa)<-[:XHasCreator]-(c:XComment)-[:XReplyOf]->(:XComment)"
                       "-[:XHasCreator]->(pb) "
                       "RETURN pa.id, count(c) ORDER BY pa.id";
    auto plan = TestRunner::getLogicalPlan(query, *conn);
    std::vector<planner::LogicalOperator*> intersects;
    collectOperators(plan->getLastOperator().get(), planner::LogicalOperatorType::INTERSECT,
        intersects);
    EXPECT_EQ(intersects.size(), 1u);
    auto result = conn->query(query);
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNumTuples(), 2u);
    auto row = result->getNext();
    EXPECT_EQ(row->getValue(0)->getValue<int64_t>(), 1);
    EXPECT_EQ(row->getValue(1)->getValue<int64_t>(), 10);
    row = result->getNext();
    EXPECT_EQ(row->getValue(0)->getValue<int64_t>(), 5);
    EXPECT_EQ(row->getValue(1)->getValue<int64_t>(), 0);
    // c.id is not read by the bare scan an intersect build side starts with, so c must still
    // be joined with its own scan.
    auto withProperty = conn->query("UNWIND [[1, 2]] AS pair "
                                    "MATCH (pa:XPerson) WHERE pa.id = pair[1] "
                                    "MATCH (pb:XPerson) WHERE pb.id = pair[2] "
                                    "OPTIONAL MATCH (pa)<-[:XHasCreator]-(c:XComment)"
                                    "-[:XReplyOf]->(:XComment)-[:XHasCreator]->(pb) "
                                    "RETURN min(c.id), max(c.id)");
    ASSERT_TRUE(withProperty->isSuccess()) << withProperty->getErrorMessage();
    row = withProperty->getNext();
    EXPECT_EQ(row->getValue(0)->getValue<int64_t>(), 10001);
    EXPECT_EQ(row->getValue(1)->getValue<int64_t>(), 19001);
}

// LDBC q30's shape outside a subquery: the probe starts from the post scan, which the reply
// build side masks. Counting the build side's bare post scan as a match moves the probe to the
// person scan and loses that mask.
TEST_F(OptimizerTest, PlainMatchIntersectKeepsMaskedPostScan) {
    ASSERT_TRUE(conn->query("CREATE NODE TABLE QPerson(id INT64, PRIMARY KEY(id));"
                            "CREATE NODE TABLE QPost(id INT64, PRIMARY KEY(id));"
                            "CREATE NODE TABLE QComment(id INT64, PRIMARY KEY(id));"
                            "CREATE REL TABLE QPostCreator(FROM QPost TO QPerson, MANY_ONE);"
                            "CREATE REL TABLE QCommentCreator(FROM QComment TO QPerson, MANY_ONE);"
                            "CREATE REL TABLE QReplyOf(FROM QComment TO QPost, MANY_ONE);"
                            "UNWIND range(0, 99) AS i CREATE (:QPerson {id: i});"
                            "UNWIND range(0, 9999) AS i CREATE (:QPost {id: i});"
                            "UNWIND range(0, 19999) AS i CREATE (:QComment {id: i});")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("UNWIND range(0, 9999) AS i "
                            "MATCH (p:QPost {id: i}), (a:QPerson {id: i % 100}) "
                            "CREATE (p)-[:QPostCreator]->(a);"
                            "UNWIND range(0, 19999) AS i "
                            "MATCH (m:QComment {id: i}), (a:QPerson {id: (i * 7) % 100}) "
                            "CREATE (m)-[:QCommentCreator]->(a);"
                            "UNWIND range(0, 9999) AS i "
                            "MATCH (m:QComment {id: i}), (p:QPost {id: (i * 3) % 10000}) "
                            "CREATE (m)-[:QReplyOf]->(p);")
                    ->isSuccess());
    const auto query = "MATCH (m:QComment)-[:QCommentCreator]->(a:QPerson), "
                       "(m)-[:QReplyOf]->(post:QPost)-[:QPostCreator]->(a) RETURN count(*)";
    auto plan = TestRunner::getLogicalPlan(query, *conn);
    std::vector<planner::LogicalOperator*> intersects;
    collectOperators(plan->getLastOperator().get(), planner::LogicalOperatorType::INTERSECT,
        intersects);
    EXPECT_EQ(intersects.size(), 1u);
    std::vector<planner::LogicalOperator*> maskers;
    collectOperators(plan->getLastOperator().get(), planner::LogicalOperatorType::SEMI_MASKER,
        maskers);
    ASSERT_EQ(maskers.size(), 1u);
    EXPECT_EQ(maskers[0]->constCast<planner::LogicalSemiMasker>().getKey()->toString(), "post._ID");
    EXPECT_EQ(getCount(*conn->query(query)), 400);
}

TEST_F(OptimizerTest, IndexScanTest) {
    auto q1 = "MATCH (a:person) "
              "WHERE a.ID = 0 AND a.fName='Alice' "
              "RETURN a.gender;";
    ASSERT_STREQ(getEncodedPlan(q1).c_str(), "Filter()IndexScan(a)");
}

TEST_F(OptimizerTest, ArithmeticIdentityEnablesIndexScan) {
    // x + 0, x * 1 etc. are simplified back to the property, so the PK lookup applies.
    auto q1 = "MATCH (a:person) WHERE a.ID + 0 = 0 RETURN a.fName;";
    ASSERT_STREQ(getEncodedPlan(q1).c_str(), "IndexScan(a)");
    auto q2 = "MATCH (a:person) WHERE a.ID * 1 = 0 RETURN a.fName;";
    ASSERT_STREQ(getEncodedPlan(q2).c_str(), "IndexScan(a)");
    auto q3 = "MATCH (a:person) WHERE 0 + a.ID = 0 RETURN a.fName;";
    ASSERT_STREQ(getEncodedPlan(q3).c_str(), "IndexScan(a)");
    auto q4 = "MATCH (a:person) WHERE a.ID - 0 = 0 RETURN a.fName;";
    ASSERT_STREQ(getEncodedPlan(q4).c_str(), "IndexScan(a)");
    auto q5 = "MATCH (a:person) WHERE a.ID / 1 = 0 RETURN a.fName;";
    ASSERT_STREQ(getEncodedPlan(q5).c_str(), "IndexScan(a)");
    // Non-identity arithmetic must keep the filter on top of a full scan.
    auto q6 = "MATCH (a:person) WHERE a.ID + 1 = 1 RETURN a.fName;";
    ASSERT_STREQ(getEncodedPlan(q6).c_str(), "Filter()S(a)");
}

TEST_F(OptimizerTest, IndexScanCostGuard) {
    // The scan estimate divides by the thread count, which the test environment sets.
    ASSERT_TRUE(conn->query("CALL threads=4;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE guard(id INT64, u INT64, flag INT64, skew INT64, "
                            "st INT64, PRIMARY KEY(id));")
                    ->isSuccess());
    // skew: half the rows share key 0, the rest are unique.
    ASSERT_TRUE(
        conn->query(
                "COPY guard FROM (UNWIND range(0, 99999) AS i RETURN i, "
                "(i * 7919) % 100000, i % 2, CASE WHEN i % 2 = 0 THEN 0 ELSE i END, i + 100000);")
            ->isSuccess());
    // st: the distinct-value estimate still counts the values overwritten here.
    ASSERT_TRUE(conn->query("MATCH (g:guard) SET g.st = 1;")->isSuccess());
    for (auto column : {"u", "flag", "skew", "st"}) {
        ASSERT_TRUE(
            conn->query(std::format("CREATE ART INDEX guard_{0} FOR (g:guard) ON (g.{0});", column))
                ->isSuccess());
    }
    auto plan = [&](const std::string& predicate) {
        return getEncodedPlan("MATCH (g:guard) WHERE " + predicate + " RETURN g.id;");
    };
    ASSERT_STREQ(plan("g.id IN [1, 2, 3]").c_str(), "IndexScan(g)");
    ASSERT_STREQ(plan("g.u = 5").c_str(), "IndexScan(g)");
    // Half the table matches: scanning is cheaper.
    ASSERT_STREQ(plan("g.flag = 1").c_str(), "Filter()S(g)");
    // A hash lookup costs more than the scan's share of a list, so a long hash list is scanned.
    ASSERT_STREQ(plan("g.id IN range(1, 100)").c_str(), "IndexScan(g)");
    ASSERT_STREQ(plan("g.id IN range(1, 5000)").c_str(), "Filter()S(g)");
    // Literal keys are counted in the index rather than estimated from an average.
    ASSERT_STREQ(plan("g.skew = 7").c_str(), "IndexScan(g)");
    ASSERT_STREQ(plan("g.skew = 0").c_str(), "Filter()S(g)");
    ASSERT_STREQ(plan("g.st = 1").c_str(), "Filter()S(g)");
    // A parameter key is estimated from the column's distinct-value count.
    ASSERT_EQ(executedPlan("MATCH (g:guard) WHERE g.u = $k RETURN g.id;", int64_t{5}),
        "IndexScan(g)");
    ASSERT_EQ(executedPlan("MATCH (g:guard) WHERE g.flag = $k RETURN g.id;", int64_t{1}),
        "Filter()S(g)");
    // The bound value isn't counted: half the rows hold 0, but the average is about two rows.
    ASSERT_EQ(executedPlan("MATCH (g:guard) WHERE g.skew = $k RETURN g.id;", int64_t{0}),
        "IndexScan(g)");
    // A hash key list that takes the index is baked into the plan, as an ART one is, so a longer
    // list in the same prepared statement is planned again and scans. The statement goes before
    // the reopen below, which closes the database ahead of the connection.
    {
        auto prepared = conn->prepare("MATCH (g:guard) WHERE g.id IN $k RETURN g.id;");
        for (const auto& [numKeys, expectedPlan] : std::vector<std::pair<int64_t, std::string>>{
                 {100, "IndexScan(g)"}, {5000, "Filter()S(g)"}}) {
            auto result =
                conn->execute(prepared.get(), std::make_pair(std::string("k"), keyList(numKeys)));
            ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
            auto* cached =
                conn->getClientContext()->getCachedPreparedStatementManager().getCachedStatement(
                    prepared->getName());
            EXPECT_EQ(planner::LogicalPlanUtil::encodeJoin(*cached->logicalPlan), expectedPlan);
        }
    }
    // After a reopen the indexes are read from disk, where keys are counted from the stored leaves.
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    createDBAndConn();
    ASSERT_STREQ(plan("g.skew = 7").c_str(), "IndexScan(g)");
    ASSERT_STREQ(plan("g.skew = 0").c_str(), "Filter()S(g)");
}

TEST_F(OptimizerTest, IndexScanCostGuardFloatingPointEqualities) {
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE fp(id INT64, flag INT64, d DOUBLE, PRIMARY KEY(id));")
            ->isSuccess());
    ASSERT_TRUE(conn->query("COPY fp FROM (UNWIND range(0, 99999) AS i RETURN i, i % 2, "
                            "CASE WHEN i % 2 = 1 THEN 1.0 ELSE -0.0 END);")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("CREATE ART INDEX fp_d FOR (f:fp) ON (f.d);")->isSuccess());
    auto plan = [&](const std::string& predicate) {
        return getEncodedPlan("MATCH (f:fp) WHERE " + predicate + " RETURN f.id;");
    };
    // A DOUBLE key is costed like any other: half the table holds 1.0, none holds 2.0, and the
    // other half holds -0.0, which a lookup of 0.0 also fetches.
    ASSERT_STREQ(plan("f.d = 1.0").c_str(), "Filter()S(f)");
    ASSERT_STREQ(plan("f.d = 2.0").c_str(), "IndexScan(f)");
    ASSERT_STREQ(plan("f.d = 0.0").c_str(), "Filter()S(f)");
    ASSERT_EQ(getCount(*conn->query("MATCH (f:fp) WHERE f.d = 0.0 RETURN count(*);")), 50000);
}

TEST_F(OptimizerTest, IndexScanCostGuardCountsUncommittedRows) {
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE pending(id INT64, u INT64, PRIMARY KEY(id));")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE ART INDEX pending_u FOR (p:pending) ON (p.u);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:pending {id: 0, u: 0});")->isSuccess());
    auto equality = "MATCH (p:pending) WHERE p.u = 5 RETURN p.id;";
    ASSERT_STREQ(getEncodedPlan(equality).c_str(), "IndexScan(p)");
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(
        conn->query("UNWIND range(1, 100000) AS i CREATE (:pending {id: i, u: i});")->isSuccess());
    // Each ART lookup would also check all 100000 uncommitted rows.
    ASSERT_STREQ(getEncodedPlan(equality).c_str(), "Filter()S(p)");
    ASSERT_TRUE(conn->query("ROLLBACK;")->isSuccess());
    ASSERT_STREQ(getEncodedPlan(equality).c_str(), "IndexScan(p)");
}

TEST_F(OptimizerTest, IndexScanCostGuardPrimaryKeyRange) {
    // The scan estimate divides by the thread count, which the test environment sets.
    ASSERT_TRUE(conn->query("CALL threads=4;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL enable_default_hash_index=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE ranged(id INT64, PRIMARY KEY(id));")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE ART INDEX ranged_pk FOR (r:ranged) ON (r.id);")->isSuccess());
    ASSERT_TRUE(
        conn->query("COPY ranged FROM (UNWIND range(0, 99999) AS i RETURN i);")->isSuccess());
    auto plan = [&](const std::string& predicate) {
        return getEncodedPlan("MATCH (r:ranged) WHERE " + predicate + " RETURN r.id;");
    };
    ASSERT_STREQ(plan("r.id < 100").c_str(), "IndexScan(r)");
    ASSERT_STREQ(plan("r.id >= 99900").c_str(), "IndexScan(r)");
    ASSERT_STREQ(plan("r.id >= 5000 AND r.id < 5100").c_str(), "IndexScan(r)");
    // A range filter costs the scan more per row than an equality, so the index wins wider ranges.
    ASSERT_STREQ(plan("r.id < 500").c_str(), "IndexScan(r)");
    // Half the table matches: scanning is cheaper.
    ASSERT_STREQ(plan("r.id >= 50000").c_str(), "Filter()S(r)");
    ASSERT_STREQ(plan("r.id > 0 AND r.id <= 50000").c_str(), "Filter()Filter()S(r)");
    // A parameter bound that scans is planned again for each execution, counting the range's
    // entries each time; the estimate counts both, so a parameter keeps the index for a wider range
    // than a literal.
    ASSERT_STREQ(plan("r.id < 1500").c_str(), "Filter()S(r)");
    ASSERT_EQ(executedPlan("MATCH (r:ranged) WHERE r.id < $k RETURN r.id;", int64_t{1500}),
        "IndexScan(r)");
    // Counting the entries again on each execution moves the break-even in, so a wider parameter
    // range scans.
    ASSERT_EQ(executedPlan("MATCH (r:ranged) WHERE r.id < $k RETURN r.id;", int64_t{2500}),
        "Filter()S(r)");
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(
        conn->query("UNWIND range(100000, 199999) AS i CREATE (:ranged {id: i});")->isSuccess());
    // The range lookup would also check all 100000 uncommitted rows.
    ASSERT_STREQ(plan("r.id < 100").c_str(), "Filter()S(r)");
    ASSERT_TRUE(conn->query("ROLLBACK;")->isSuccess());
    ASSERT_STREQ(plan("r.id < 100").c_str(), "IndexScan(r)");
    // After a reopen the index is read from disk, where ranges are counted from the stored leaves.
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    createDBAndConn();
    ASSERT_TRUE(conn->query("CALL threads=4;")->isSuccess());
    ASSERT_STREQ(plan("r.id < 100").c_str(), "IndexScan(r)");
    ASSERT_STREQ(plan("r.id >= 50000").c_str(), "Filter()S(r)");
}

TEST_F(OptimizerTest, IndexScanCostGuardPrimaryKeyRangeResults) {
    // The scan estimate divides by the thread count, which the test environment sets.
    ASSERT_TRUE(conn->query("CALL threads=4;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL enable_default_hash_index=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE rr(id INT64, PRIMARY KEY(id));")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE ART INDEX rr_pk FOR (r:rr) ON (r.id);")->isSuccess());
    ASSERT_TRUE(conn->query("COPY rr FROM (UNWIND range(0, 99999) AS i RETURN i);")->isSuccess());
    auto count = [&](const std::string& predicate) {
        auto result = conn->query("MATCH (r:rr) WHERE " + predicate + " RETURN count(*);");
        EXPECT_TRUE(result->isSuccess()) << result->getErrorMessage();
        return result->getNext()->getValue(0)->getValue<int64_t>();
    };
    auto plan = [&](const std::string& predicate) {
        return getEncodedPlan("MATCH (r:rr) WHERE " + predicate + " RETURN r.id;");
    };
    ASSERT_STREQ(plan("r.id >= 50000").c_str(), "Filter()S(r)");
    ASSERT_EQ(count("r.id >= 50000"), 50000);
    ASSERT_TRUE(conn->query("MATCH (r:rr) WHERE r.id < 100 DELETE r;")->isSuccess());
    // A parameter bound is baked into the plan only when the scan wins: a plan that keeps the index
    // serves every later value, as it always has.
    auto prepared = conn->prepare("MATCH (r:rr) WHERE r.id >= $x RETURN count(*);");
    auto explained = conn->prepare("EXPLAIN MATCH (r:rr) WHERE r.id >= $x RETURN count(*);");
    for (const auto& [x, expected, usesIndex] : std::vector<std::tuple<int64_t, int64_t, bool>>{
             {0, 99900, false}, {99900, 100, true}, {0, 99900, true}}) {
        auto result = conn->execute(prepared.get(), std::make_pair(std::string("x"), x));
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), expected);
        auto plan = conn->execute(explained.get(), std::make_pair(std::string("x"), x));
        ASSERT_TRUE(plan->isSuccess()) << plan->getErrorMessage();
        ASSERT_EQ(plan->toString().find("PRIMARY_KEY_SCAN") != std::string::npos, usesIndex);
    }
    // Both parameter bounds are evaluated: a wide pair scans, and as a scanned range is planned
    // again for each execution, a narrow pair then keeps the index.
    {
        auto twoBounds =
            conn->prepare("MATCH (r:rr) WHERE r.id >= $lo AND r.id < $hi RETURN r.id;");
        for (const auto& [lo, hi, expectedPlan] :
            std::vector<std::tuple<int64_t, int64_t, std::string>>{
                {1000, 90000, "Filter()Filter()S(r)"}, {5000, 5100, "IndexScan(r)"}}) {
            auto result = conn->execute(twoBounds.get(), std::make_pair(std::string("lo"), lo),
                std::make_pair(std::string("hi"), hi));
            ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
            EXPECT_EQ(result->getNumTuples(), static_cast<uint64_t>(hi - lo));
            auto* cached =
                conn->getClientContext()->getCachedPreparedStatementManager().getCachedStatement(
                    twoBounds->getName());
            EXPECT_EQ(planner::LogicalPlanUtil::encodeJoin(*cached->logicalPlan), expectedPlan);
        }
    }
    // A NULL bound matches nothing and keeps the index, which returns no rows at once; inverted
    // bounds count no entries.
    ASSERT_STREQ(plan("r.id >= CAST(NULL AS INT64)").c_str(), "IndexScan(r)");
    ASSERT_EQ(count("r.id >= CAST(NULL AS INT64)"), 0);
    ASSERT_STREQ(plan("r.id >= 6000 AND r.id < 5000").c_str(), "IndexScan(r)");
    ASSERT_EQ(count("r.id >= 6000 AND r.id < 5000"), 0);
    // A bound on a SERIAL key is a cast of the literal, evaluated for the estimate.
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE rs(id SERIAL, v INT64, PRIMARY KEY(id));")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE ART INDEX rs_pk FOR (r:rs) ON (r.id);")->isSuccess());
    ASSERT_TRUE(conn->query("UNWIND range(0, 99999) AS i CREATE (:rs {v: i});")->isSuccess());
    auto serialPlan = [&](const std::string& predicate) {
        return getEncodedPlan("MATCH (r:rs) WHERE " + predicate + " RETURN r.v;");
    };
    ASSERT_STREQ(serialPlan("r.id < 100").c_str(), "IndexScan(r)");
    ASSERT_STREQ(serialPlan("r.id >= 50000").c_str(), "Filter()S(r)");
    // A parameter bound on a SERIAL key is a cast of the parameter, evaluated at its value.
    ASSERT_EQ(executedPlan("MATCH (r:rs) WHERE r.id >= $k RETURN r.v;", int64_t{50000}),
        "Filter()S(r)");
    ASSERT_EQ(executedPlan("MATCH (r:rs) WHERE r.id >= $k RETURN r.v;", int64_t{99900}),
        "IndexScan(r)");
    // A DOUBLE key is costed as other keys are. NaN sorts above every number in the index, as in a
    // filter, so a narrow range at the top returns the NaN row through the index.
    ASSERT_TRUE(conn->query("CREATE NODE TABLE rd(id DOUBLE, PRIMARY KEY(id));")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE ART INDEX rd_pk FOR (r:rd) ON (r.id);")->isSuccess());
    ASSERT_TRUE(conn->query("COPY rd FROM (UNWIND range(1, 100000) AS i RETURN cast(i AS DOUBLE));")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:rd {id: cast('nan' AS DOUBLE)});")->isSuccess());
    ASSERT_STREQ(getEncodedPlan("MATCH (r:rd) WHERE r.id >= 0.0 RETURN r.id;").c_str(),
        "Filter()S(r)");
    ASSERT_STREQ(getEncodedPlan("MATCH (r:rd) WHERE r.id >= 99999.5 RETURN r.id;").c_str(),
        "IndexScan(r)");
    auto result = conn->query("MATCH (r:rd) WHERE r.id >= 99999.5 RETURN count(*);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 2);
    // A scanned range leaves a DOUBLE equality to the cost guard; its NaN rows match either way.
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE rf(id INT64, d DOUBLE, PRIMARY KEY(id));")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE ART INDEX rf_pk FOR (r:rf) ON (r.id);")->isSuccess());
    ASSERT_TRUE(conn->query("COPY rf FROM (UNWIND range(0, 99999) AS i RETURN i, CASE WHEN i < 2 "
                            "THEN cast('nan' AS DOUBLE) ELSE i * 1.0 END);")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("CREATE ART INDEX rf_d FOR (r:rf) ON (r.d);")->isSuccess());
    const std::string nanQuery = "MATCH (r:rf) WHERE r.id >= 1 AND r.d = cast('nan' AS DOUBLE) ";
    ASSERT_STREQ(getEncodedPlan(nanQuery + "RETURN r.id;").c_str(), "Filter()IndexScan(r)");
    result = conn->query(nanQuery + "RETURN count(*);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 1);
}

TEST_F(OptimizerTest, IndexScanCostGuardArtPrimaryKeyList) {
    // The scan estimate divides by the thread count, which the test environment sets.
    ASSERT_TRUE(conn->query("CALL threads=4;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL enable_default_hash_index=false;")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE artpk(id INT64, v INT64, PRIMARY KEY(id));")->isSuccess());
    ASSERT_TRUE(conn->query("COPY artpk FROM (UNWIND range(0, 99999) AS i RETURN i, i % 10);")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("CREATE ART INDEX artpk_id FOR (a:artpk) ON (a.id);")->isSuccess());
    // An ART lookup per key costs several times the scan's share of the list.
    ASSERT_STREQ(getEncodedPlan("MATCH (a:artpk) WHERE a.id IN range(1, 20) RETURN a.v;").c_str(),
        "IndexScan(a)");
    ASSERT_STREQ(getEncodedPlan("MATCH (a:artpk) WHERE a.id IN range(1, 800) RETURN a.v;").c_str(),
        "Filter()S(a)");
    // Whether the index wins depends on the list's size, so a parameter list is baked into the
    // plan and the statement is planned again for each list.
    auto prepared = conn->prepare("MATCH (a:artpk) WHERE a.id IN $k RETURN a.v;");
    auto result = conn->execute(prepared.get(), std::make_pair(std::string("k"), keyList(10)));
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    auto* cached = conn->getClientContext()->getCachedPreparedStatementManager().getCachedStatement(
        prepared->getName());
    EXPECT_EQ(planner::LogicalPlanUtil::encodeJoin(*cached->logicalPlan), "IndexScan(a)");
    EXPECT_TRUE(cached->hasBakedParameters);
    // The estimate counts that planning, so 50 keys take the index as a literal list and the scan
    // as a parameter.
    ASSERT_STREQ(getEncodedPlan("MATCH (a:artpk) WHERE a.id IN range(1, 50) RETURN a.v;").c_str(),
        "IndexScan(a)");
    ASSERT_EQ(executedPlan("MATCH (a:artpk) WHERE a.id IN $k RETURN a.id;", keyList(50)),
        "Filter()S(a)");
}

TEST_F(OptimizerTest, IndexScanCostGuardReplansKeyListsOnLargeTables) {
    // On one thread, planning again costs at most a tenth of scanning for one key from about
    // 240,000 rows, so a prepared key list is planned for each execution even when it scans.
    ASSERT_TRUE(conn->query("CALL threads=1;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE big(id INT64, PRIMARY KEY(id));")->isSuccess());
    ASSERT_TRUE(conn->query("COPY big FROM (UNWIND range(0, 299999) AS i RETURN i);")->isSuccess());
    auto prepared = conn->prepare("MATCH (b:big) WHERE b.id IN $k RETURN b.id;");
    for (const auto& [numKeys, expectedPlan] : std::vector<std::pair<int64_t, std::string>>{
             {100000, "Filter()S(b)"}, {1, "IndexScan(b)"}}) {
        auto result =
            conn->execute(prepared.get(), std::make_pair(std::string("k"), keyList(numKeys)));
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        EXPECT_EQ(result->getNumTuples(), static_cast<uint64_t>(numKeys));
        auto* cached =
            conn->getClientContext()->getCachedPreparedStatementManager().getCachedStatement(
                prepared->getName());
        EXPECT_EQ(planner::LogicalPlanUtil::encodeJoin(*cached->logicalPlan), expectedPlan);
        EXPECT_TRUE(cached->hasBakedParameters);
    }
}

static int64_t plusOne(int32_t x) {
    return x + 1;
}

// The binder compares a key narrower than the constant through a cast of the key, as an INT32 key
// against an INT64 literal. The index still serves the comparison, and a constant outside the key's
// range matches nothing.
TEST_F(OptimizerTest, IndexScanOnNarrowIntegerKeys) {
    ASSERT_TRUE(conn->query("CALL threads=4;")->isSuccess());
    for (const auto& [type, numRows] : std::vector<std::pair<std::string, int64_t>>{{"INT8", 100},
             {"INT16", 30000}, {"INT32", 100000}, {"INT64", 100000}, {"UINT8", 100},
             {"UINT16", 30000}, {"UINT32", 100000}, {"UINT64", 100000}}) {
        ASSERT_TRUE(
            conn->query(
                    std::format("CREATE NODE TABLE k_{0}(id {0}, v INT64, PRIMARY KEY(id));", type))
                ->isSuccess());
        ASSERT_TRUE(conn->query(std::format("COPY k_{0} FROM (UNWIND range(0, {1}) AS i RETURN "
                                            "cast(i AS {0}), i);",
                                    type, numRows - 1))
                        ->isSuccess());
        auto numMatches = [&](const std::string& predicate) {
            auto query = std::format("MATCH (k:k_{}) WHERE {} RETURN k.v;", type, predicate);
            EXPECT_EQ(getEncodedPlan(query), "IndexScan(k)") << query;
            auto result = conn->query(query);
            EXPECT_TRUE(result->isSuccess()) << query << ": " << result->getErrorMessage();
            return result->getNumTuples();
        };
        EXPECT_EQ(numMatches("k.id = 5"), 1u) << type;
        EXPECT_EQ(numMatches("5 = k.id"), 1u) << type;
        EXPECT_EQ(numMatches("k.id = -1"), 0u) << type;
        EXPECT_EQ(numMatches("k.id = 100000000000"), 0u) << type;
        // An INT128 literal.
        EXPECT_EQ(numMatches("k.id = 9223372036854775808"), 0u) << type;
        if (numRows == 100000) {
            EXPECT_EQ(numMatches("k.id IN [5, -1, 7, 100000000000]"), 2u) << type;
        }
        // A prepared key outside the key's range runs on the same physical plan and matches
        // nothing.
        auto prepared =
            conn->prepare(std::format("MATCH (k:k_{}) WHERE k.id = $k RETURN k.v;", type));
        const planner::LogicalPlan* logicalPlan = nullptr;
        const processor::PhysicalPlan* physicalPlan = nullptr;
        for (const auto& [key, expected] :
            std::vector<std::pair<int64_t, uint64_t>>{{5, 1}, {-1, 0}, {100000000000, 0}, {7, 1}}) {
            auto result = conn->execute(prepared.get(), std::make_pair(std::string("k"), key));
            ASSERT_TRUE(result->isSuccess()) << type << ": " << result->getErrorMessage();
            EXPECT_EQ(result->getNumTuples(), expected) << type << " key " << key;
            auto* cached =
                conn->getClientContext()->getCachedPreparedStatementManager().getCachedStatement(
                    prepared->getName());
            EXPECT_EQ(planner::LogicalPlanUtil::encodeJoin(*cached->logicalPlan), "IndexScan(k)")
                << type;
            ASSERT_NE(cached->physicalPlanCache, nullptr) << type;
            EXPECT_FALSE(cached->hasBakedParameters) << type;
            if (physicalPlan == nullptr) {
                logicalPlan = cached->logicalPlan.get();
                physicalPlan = cached->physicalPlanCache.get();
            }
            EXPECT_EQ(cached->logicalPlan.get(), logicalPlan) << type << " key " << key;
            EXPECT_EQ(cached->physicalPlanCache.get(), physicalPlan) << type << " key " << key;
        }
    }
    // A parameter list with a NULL and keys outside the key's range.
    std::vector<std::unique_ptr<common::Value>> keys;
    for (auto key : {int64_t{5}, int64_t{-1}, int64_t{3000000000}}) {
        keys.push_back(std::make_unique<common::Value>(key));
    }
    keys.push_back(std::make_unique<common::Value>(
        common::Value::createNullValue(common::LogicalType::INT64())));
    auto keyQuery = "MATCH (k:k_INT32) WHERE k.id IN $k RETURN k.v;";
    auto keyValues =
        common::Value(common::LogicalType::LIST(common::LogicalType::INT64()), std::move(keys));
    ASSERT_EQ(executedPlan(keyQuery, keyValues), "IndexScan(k)");
    auto keyResult = conn->execute(conn->prepare(keyQuery).get(),
        std::make_pair(std::string("k"), std::move(keyValues)));
    ASSERT_TRUE(keyResult->isSuccess()) << keyResult->getErrorMessage();
    EXPECT_EQ(keyResult->getNumTuples(), 1u);
    // A UINT64 key above the INT64 range, by literal and by INT128 parameter.
    ASSERT_TRUE(conn->query("CREATE (:k_UINT64 {id: 18446744073709551615, v: -1});")->isSuccess());
    auto uintQuery = "MATCH (k:k_UINT64) WHERE k.id = 18446744073709551615 RETURN k.v;";
    ASSERT_STREQ(getEncodedPlan(uintQuery).c_str(), "IndexScan(k)");
    ASSERT_EQ(getCount(*conn->query(uintQuery)), -1);
    auto maxKey = common::Value(common::int128_t(std::numeric_limits<uint64_t>::max()));
    auto uintParamQuery = "MATCH (k:k_UINT64) WHERE k.id = $k RETURN k.v;";
    ASSERT_EQ(executedPlan(uintParamQuery, maxKey), "IndexScan(k)");
    ASSERT_EQ(getCount(*conn->execute(conn->prepare(uintParamQuery).get(),
                  std::make_pair(std::string("k"), maxKey))),
        -1);
    // A narrowing cast, a DOUBLE comparison and a user-defined cast keep the filter.
    conn->createScalarFunction("CAST_TO_WIDE",
        std::vector<common::LogicalTypeID>{common::LogicalTypeID::INT32},
        common::LogicalTypeID::INT64, &plusOne);
    ASSERT_TRUE(conn->query("CREATE TYPE WIDE AS INT64;")->isSuccess());
    for (const auto& [table, predicate] :
        std::vector<std::pair<std::string, std::string>>{{"k_UINT8", "CAST(k.id AS INT8) = 5"},
            {"k_UINT8", "k.id = 5.0"}, {"k_INT32", "CAST(k.id AS WIDE) = 6"}}) {
        auto query = std::format("MATCH (k:{}) WHERE {} RETURN k.v;", table, predicate);
        EXPECT_EQ(getEncodedPlan(query), "Filter()S(k)") << query;
        EXPECT_EQ(getCount(*conn->query(query)), 5) << query;
    }
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE s(id INT64, w INT32, PRIMARY KEY(id));")->isSuccess());
    ASSERT_TRUE(conn->query("COPY s FROM (UNWIND range(0, 99999) AS i RETURN i, cast(i AS INT32));")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("CREATE ART INDEX s_w FOR (s:s) ON (s.w);")->isSuccess());
    for (const auto& [predicate, expected] :
        std::vector<std::pair<std::string, int64_t>>{{"s.w = 5", 1}, {"s.w = 100000000000", 0}}) {
        auto query = "MATCH (s:s) WHERE " + predicate + " RETURN count(*);";
        EXPECT_EQ(getEncodedPlan(query), "IndexScan(s)") << query;
        EXPECT_EQ(getCount(*conn->query(query)), expected) << query;
    }
    auto secondaryQuery = "MATCH (s:s) WHERE s.w = $k RETURN s.id;";
    auto secondary = conn->prepare(secondaryQuery);
    for (const auto& [key, expected] :
        std::vector<std::pair<int64_t, uint64_t>>{{5, 1}, {100000000000, 0}}) {
        auto result = conn->execute(secondary.get(), std::make_pair(std::string("k"), key));
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        EXPECT_EQ(result->getNumTuples(), expected) << key;
    }
    ASSERT_EQ(executedPlan(secondaryQuery, int64_t{5}), "IndexScan(s)");
}

TEST_F(OptimizerTest, RemoveUnnecessaryJoinTest) {
    auto q1 = "MATCH (a:person)-[e:knows]->(b:person) "
              "HINT (a JOIN e) JOIN b "
              "RETURN e.date;";
    ASSERT_STREQ(getEncodedPlan(q1).c_str(), "E(b)S(a)");
}

TEST_F(OptimizerTest, RemoveUnnecessaryJoinNullableKeyTest) {
    // b can be NULL after each OPTIONAL MATCH form, so the join with S(b) stays.
    auto q1 = "MATCH (a:person) OPTIONAL MATCH (a)-[:studyAt]->(b:organisation) "
              "WITH a, b MATCH (b) RETURN a.ID;";
    ASSERT_STREQ(getEncodedPlan(q1).c_str(),
        "HJ(b._ID){HJ(a._ID){S(a)}{HJ(a._ID){}{E(b)S(a)}}}{S(b)}");
    auto q2 = "MATCH (a:person) WHERE a.ID < 3 OPTIONAL MATCH (b:organisation) "
              "WHERE b.score > 1000 WITH a, b MATCH (b) RETURN a.ID;";
    ASSERT_STREQ(getEncodedPlan(q2).c_str(), "HJ(b._ID){CP(){Filter()S(a)}{Filter()S(b)}}{S(b)}");
    auto q3 = "OPTIONAL MATCH (b:organisation) WHERE b.score > 1000 WITH b MATCH (b) RETURN b.ID;";
    ASSERT_STREQ(getEncodedPlan(q3).c_str(), "HJ(b._ID){Filter()S(b)}{S(b)}");
    // a is the LEFT join's probe key and MERGE creates b, so neither is NULL: the join goes.
    auto q4 = "MATCH (a:person) OPTIONAL MATCH (a)-[:studyAt]->(b:organisation) "
              "WITH a, b MATCH (a) RETURN b.ID;";
    ASSERT_STREQ(getEncodedPlan(q4).c_str(),
        "HJ(a._ID){S(a)}{HJ(a._ID){}{HJ(b._ID){S(b)}{E(b)S(a)}}}");
    auto q5 = "MATCH (a:person) WHERE a.ID = 0 "
              "MERGE (a)-[:studyAt]->(b:organisation {ID: 100}) WITH a, b MATCH (b) RETURN a.ID;";
    ASSERT_STREQ(getEncodedPlan(q5).c_str(),
        "Filter()HJ(a._ID){IndexScan(a)}{HJ(b._ID){IndexScan(b)}{E(b)S(a)}}");
    auto q6 = "MATCH (a:person) WHERE a.ID = 0 MERGE (b:organisation {ID: 100}) "
              "WITH a, b MATCH (b) RETURN a.ID;";
    ASSERT_STREQ(getEncodedPlan(q6).c_str(), "Filter()CP(){IndexScan(a)}{IndexScan(b)}");
    auto q7 = "MERGE (b:organisation {ID: 100}) WITH b MATCH (b) RETURN b.ID;";
    ASSERT_STREQ(getEncodedPlan(q7).c_str(), "Filter()IndexScan(b)");
    // After an update the scan is the probe side.
    auto q8 = "MATCH (a:person) OPTIONAL MATCH (a)-[:studyAt]->(b:organisation) "
              "SET a.age = a.age WITH a, b MATCH (b) RETURN a.ID;";
    ASSERT_STREQ(getEncodedPlan(q8).c_str(),
        "HJ(b._ID){S(b)}{HJ(a._ID){S(a)}{HJ(a._ID){}{E(b)S(a)}}}");
    auto q9 = "MATCH (a:person) OPTIONAL MATCH (a)-[:studyAt]->(b:organisation) "
              "SET a.age = a.age WITH a, b MATCH (a) RETURN b.ID;";
    ASSERT_STREQ(getEncodedPlan(q9).c_str(),
        "HJ(a._ID){S(a)}{HJ(a._ID){}{HJ(b._ID){S(b)}{E(b)S(a)}}}");
}

TEST_F(OptimizerTest, MergeConsecutiveMatch) {
    auto q1 = "MATCH (a:person) MATCH (b:person) WHERE b.ID=0 MATCH (a)-[]->(b) "
              "RETURN COUNT(*);";
    if (common::DEFAULT_EXTEND_DIRECTION == common::ExtendDirection::FWD) {
        ASSERT_STREQ(getEncodedPlan(q1).c_str(), "HJ(b._ID){E(b)S(a)}{IndexScan(b)}");
    } else {
        ASSERT_STREQ(getEncodedPlan(q1).c_str(), "E(a)IndexScan(b)");
    }
}

TEST_F(OptimizerTest, PkScanTest) {
    auto q1 = "MATCH (a:person {ID:24189255811663})-[f]->(b) RETURN b;";
    auto ans = getEncodedPlan(q1);
    ASSERT_TRUE(
        ans == "HJ(b._ID){S(b)}{E(b)IndexScan(a)}" || ans == "HJ(b._ID){E(b)IndexScan(a)}{S(b)}");
}

TEST_F(OptimizerTest, FilterDifferentPropertiesTest) {
    auto q1 = "MATCH (a:person {gender:1})-[f]->(b:person {age: 30}) RETURN b;";
    auto ans = getEncodedPlan(q1);
    ASSERT_TRUE(ans == "HJ(b._ID){E(b)Filter()S(a)}{Filter()S(b)}" ||
                ans == "HJ(a._ID){E(a)Filter()S(b)}{Filter()S(a)}");
}

TEST_F(OptimizerTest, SingleNodeTwoHopJoins) {
    if (common::DEFAULT_EXTEND_DIRECTION != common::ExtendDirection::BOTH) {
        GTEST_SKIP();
    }
#if defined(WIN32)
    // Skip on windows as we don't generate consistent plan as on other platforms.
    // TODO(Guodong/Xiyang): We should make sure the plan is consistent on all platforms.
    GTEST_SKIP();
#else
    // The payload-fetch joins below are small-outer (a single bound row fanning out to a
    // few neighbours) over a larger node table, so the lookup join wins the cost
    // competition against the hash join and the bare scans disappear into LKP ops.
    auto q1 =
        "MATCH (a:person)-[e:knows]->(b:person)-[e2:knows]->(c:person) WHERE b.ID=0 RETURN a,b,c;";
    ASSERT_STREQ(getEncodedPlan(q1).c_str(), "LKP(c._ID)LKP(a._ID)E(c)E(a)IndexScan(b)");
    auto q2 = "MATCH (a:person)-[e:knows]->(b:person)-[e2:knows]->(c:person) WHERE a.ID=0 "
              "RETURN a,b,c;";
    ASSERT_STREQ(getEncodedPlan(q2).c_str(), "LKP(b._ID)LKP(c._ID)E(c)E(b)IndexScan(a)");
    auto q3 = "MATCH (a:person)-[e:knows]->(b:person)-[e2:knows]->(c:person) WHERE c.ID=0 "
              "RETURN a,b,c;";
    ASSERT_STREQ(getEncodedPlan(q3).c_str(), "LKP(b._ID)LKP(a._ID)E(a)E(b)IndexScan(c)");
#endif
}

TEST_F(OptimizerTest, LookupJoinCountsFlatOuterRows) {
    if (common::DEFAULT_EXTEND_DIRECTION != common::ExtendDirection::BOTH) {
        GTEST_SKIP();
    }
    // Every outer node has 20 neighbours, so the lookup probes 20 times the outer side's
    // factorized estimate. lkp_big's 2,000 probes exceed the cap, although they are fewer than
    // the 5,000 rows a scan of lkp_target reads. lkp_mid's 1,000 probes are within the cap but
    // more than the 500 rows of lkp_mid_target. lkp_small's 200 probes pass both.
    constexpr auto cap = common::PlannerKnobs::LOOKUP_JOIN_MAX_OUTER_CARDINALITY;
    static_assert(100 <= cap && 100 * 20 > cap && 100 * 20 < 5000);
    static_assert(50 * 20 <= cap && 50 * 20 > 500 && 10 * 20 <= cap);
    for (auto query : {"CREATE NODE TABLE lkp_big(id INT64, PRIMARY KEY(id));",
             "CREATE NODE TABLE lkp_mid(id INT64, PRIMARY KEY(id));",
             "CREATE NODE TABLE lkp_small(id INT64, PRIMARY KEY(id));",
             "CREATE NODE TABLE lkp_target(id INT64, name STRING, PRIMARY KEY(id));",
             "CREATE NODE TABLE lkp_mid_target(id INT64, name STRING, PRIMARY KEY(id));",
             "CREATE REL TABLE lkp_big_to(FROM lkp_big TO lkp_target);",
             "CREATE REL TABLE lkp_mid_to(FROM lkp_mid TO lkp_mid_target);",
             "CREATE REL TABLE lkp_small_to(FROM lkp_small TO lkp_target);",
             "UNWIND range(0, 99) AS i CREATE (:lkp_big {id: i});",
             "UNWIND range(0, 49) AS i CREATE (:lkp_mid {id: i});",
             "UNWIND range(0, 9) AS i CREATE (:lkp_small {id: i});",
             "UNWIND range(0, 4999) AS i CREATE (:lkp_target {id: i, name: CAST(i AS STRING)});",
             "UNWIND range(0, 499) AS i CREATE (:lkp_mid_target {id: i, name: CAST(i AS STRING)});",
             "MATCH (a:lkp_big), (t:lkp_target) WHERE t.id % 250 = a.id "
             "CREATE (a)-[:lkp_big_to]->(t);",
             "MATCH (a:lkp_mid), (t:lkp_mid_target) WHERE t.id % 25 = a.id % 25 "
             "CREATE (a)-[:lkp_mid_to]->(t);",
             "MATCH (a:lkp_small), (t:lkp_target) WHERE t.id % 250 = a.id "
             "CREATE (a)-[:lkp_small_to]->(t);"}) {
        auto result = conn->query(query);
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    }
    using planner::LogicalOperator;
    using planner::LogicalOperatorType;
    std::function<const LogicalOperator*(const LogicalOperator*)> findLookup =
        [&](const LogicalOperator* op) -> const LogicalOperator* {
        if (op->getOperatorType() == LogicalOperatorType::QUERY_PRIMARY_KEY_LOOKUP) {
            return op;
        }
        for (auto i = 0u; i < op->getNumChildren(); ++i) {
            if (auto* lookup = findLookup(op->getChild(i).get())) {
                return lookup;
            }
        }
        return nullptr;
    };
    for (auto query : {"MATCH (a:lkp_big)-[:lkp_big_to]->(t:lkp_target) RETURN t.name;",
             "MATCH (a:lkp_mid)-[:lkp_mid_to]->(t:lkp_mid_target) RETURN t.name;"}) {
        auto plan = getRoot(query);
        EXPECT_EQ(findLookup(plan->getLastOperator().get()), nullptr) << query;
        EXPECT_TRUE(hasOperatorType(plan->getLastOperator().get(), LogicalOperatorType::HASH_JOIN))
            << query;
    }
    auto plan = getRoot("MATCH (a:lkp_small)-[:lkp_small_to]->(t:lkp_target) RETURN t.name;");
    auto* lookup = findLookup(plan->getLastOperator().get());
    ASSERT_NE(lookup, nullptr);
    // The lookup reports its flat input rows, not the 10 factorized ones.
    EXPECT_EQ(lookup->getCardinality(), 10u * 20);
}

static planner::RecursiveJoinType getPathTracking(const planner::LogicalOperator* op) {
    if (op->getOperatorType() == planner::LogicalOperatorType::PATH_PROPERTY_PROBE) {
        return op->constCast<planner::LogicalPathPropertyProbe>().getJoinType();
    }
    for (auto i = 0u; i < op->getNumChildren(); ++i) {
        if (op->getChild(i)->getOperatorType() != planner::LogicalOperatorType::EMPTY_RESULT) {
            return getPathTracking(op->getChild(i).get());
        }
    }
    throw std::runtime_error("no path property probe in the plan");
}

// In the query part that matches the path, LENGTH(p) reads the recursive rel's length, so the
// search returns lengths without tracking paths. After WITH p the rel is out of scope, and the
// length comes from the path value.
TEST_F(OptimizerTest, PathLengthSkipsPathsWhereRelIsBound) {
    auto plan = getRoot("MATCH p = (a:person)-[:knows* SHORTEST 1..3]-(b:person) WHERE a.ID = 0 "
                        "RETURN b.ID, length(p);");
    EXPECT_EQ(getPathTracking(plan->getLastOperator().get()),
        planner::RecursiveJoinType::TRACK_NONE);
    plan = getRoot("MATCH p = (a:person)-[:knows* SHORTEST 1..3]-(b:person) WHERE a.ID = 0 "
                   "WITH p RETURN length(p);");
    EXPECT_EQ(getPathTracking(plan->getLastOperator().get()),
        planner::RecursiveJoinType::TRACK_PATH);
}

static const planner::LogicalOperator* findLookupJoin(const planner::LogicalOperator* op) {
    if (op->getOperatorType() == planner::LogicalOperatorType::QUERY_PRIMARY_KEY_LOOKUP) {
        return op;
    }
    for (auto i = 0u; i < op->getNumChildren(); ++i) {
        if (auto* lookup = findLookupJoin(op->getChild(i).get())) {
            return lookup;
        }
    }
    return nullptr;
}

// IC7's shape: one lkc_src node reaches 100 lkc_mid nodes, each with 20 edges to lkc_target. The
// lookup on t probes once per mid and target, 2,000 flat rows, over the cap; the last hop alone
// gives 20, and a scan of lkc_target reads 5,000 rows.
TEST_F(OptimizerTest, LookupJoinCountsEarlierHopFanOut) {
    if (common::DEFAULT_EXTEND_DIRECTION != common::ExtendDirection::BOTH) {
        GTEST_SKIP();
    }
    constexpr auto cap = common::PlannerKnobs::LOOKUP_JOIN_MAX_OUTER_CARDINALITY;
    static_assert(20 <= cap && 100 * 20 > cap && 100 * 20 < 5000);
    for (auto query : {"CREATE NODE TABLE lkc_src(id INT64, PRIMARY KEY(id));",
             "CREATE NODE TABLE lkc_mid(id INT64, PRIMARY KEY(id));",
             "CREATE NODE TABLE lkc_target(id INT64, name STRING, PRIMARY KEY(id));",
             "CREATE REL TABLE lkc_to_mid(FROM lkc_src TO lkc_mid);",
             "CREATE REL TABLE lkc_to_target(FROM lkc_mid TO lkc_target);",
             "CREATE (:lkc_src {id: 0});", "UNWIND range(0, 99) AS i CREATE (:lkc_mid {id: i});",
             "UNWIND range(0, 4999) AS i CREATE (:lkc_target {id: i, name: CAST(i AS STRING)});",
             "MATCH (s:lkc_src), (m:lkc_mid) CREATE (s)-[:lkc_to_mid]->(m);",
             "MATCH (m:lkc_mid), (t:lkc_target) WHERE t.id < 2000 AND t.id % 100 = m.id "
             "CREATE (m)-[:lkc_to_target]->(t);"}) {
        auto result = conn->query(query);
        ASSERT_TRUE(result->isSuccess()) << query << ": " << result->getErrorMessage();
    }
    auto plan = getRoot("MATCH (s:lkc_src {id: 0})-[:lkc_to_mid]->(m:lkc_mid)-[:lkc_to_target]->"
                        "(t:lkc_target) RETURN t.name;");
    EXPECT_EQ(findLookupJoin(plan->getLastOperator().get()), nullptr);
    EXPECT_TRUE(
        hasOperatorType(plan->getLastOperator().get(), planner::LogicalOperatorType::HASH_JOIN));
}

static bool hasNodeIDOnlyScan(const planner::LogicalOperator* op) {
    if (op->getOperatorType() == planner::LogicalOperatorType::SCAN_NODE_TABLE) {
        auto& scan = op->constCast<planner::LogicalScanNodeTable>();
        if (scan.getScanType() == planner::LogicalScanNodeTableType::SCAN &&
            scan.getProperties().empty()) {
            return true;
        }
    }
    for (auto i = 0u; i < op->getNumChildren(); ++i) {
        if (hasNodeIDOnlyScan(op->getChild(i).get())) {
            return true;
        }
    }
    return false;
}

// The second MATCH rescans a's 1,000 lkr_person rows by node ID, and the planner estimates that
// scan at the outer side's few rows. With one organisation per person the lookup on b has no more
// probes than outer rows, the outer join does not mask the scan, and the lookup would probe every
// person.
TEST_F(OptimizerTest, LookupJoinSkipsCorrelatedNodeScan) {
    for (auto query : {"CREATE NODE TABLE lkr_person(id INT64, name STRING, PRIMARY KEY(id));",
             "CREATE NODE TABLE lkr_org(id INT64, name STRING, PRIMARY KEY(id));",
             "CREATE REL TABLE lkr_works(FROM lkr_person TO lkr_org, MANY_ONE);",
             "UNWIND range(0, 999) AS i CREATE (:lkr_person {id: i, name: CAST(i AS STRING)});",
             "UNWIND range(0, 499) AS i CREATE (:lkr_org {id: i, name: CAST(i AS STRING)});",
             "MATCH (a:lkr_person), (b:lkr_org) WHERE b.id = a.id % 500 "
             "CREATE (a)-[:lkr_works]->(b);",
             "ANALYZE;"}) {
        auto result = conn->query(query);
        ASSERT_TRUE(result->isSuccess()) << query << ": " << result->getErrorMessage();
    }
    for (auto query : {"UNWIND [0, 125, 250] AS i MATCH (a:lkr_person) WHERE a.id = i "
                       "MATCH (a)-[:lkr_works]->(b:lkr_org) RETURN b.name, a.id;",
             "MATCH (a:lkr_person {id: 7}) WITH a "
             "MATCH (a)-[:lkr_works]->(b:lkr_org) RETURN b.name, a.id;",
             "MATCH (a:lkr_person) WHERE a.name = '7' WITH a, count(*) AS k "
             "MATCH (a)-[:lkr_works]->(b:lkr_org) RETURN b.name, a.id;"}) {
        auto plan = getRoot(query);
        std::vector<planner::LogicalOperator*> lookups;
        collectOperators(plan->getLastOperator().get(),
            planner::LogicalOperatorType::QUERY_PRIMARY_KEY_LOOKUP, lookups);
        for (auto* lookup : lookups) {
            EXPECT_FALSE(hasNodeIDOnlyScan(lookup)) << query;
        }
    }
    // Two persons per organisation: the lookup on a has more probes than outer rows, so the outer
    // join masks the rescan of b (probe side accumulated) and the lookup stays.
    auto plan = getRoot("MATCH (b:lkr_org {id: 7}) WITH b "
                        "MATCH (b)<-[:lkr_works]-(a:lkr_person) RETURN a.name, b.id;");
    std::vector<planner::LogicalOperator*> lookups;
    collectOperators(plan->getLastOperator().get(),
        planner::LogicalOperatorType::QUERY_PRIMARY_KEY_LOOKUP, lookups);
    ASSERT_EQ(lookups.size(), 1u);
    EXPECT_TRUE(hasNodeIDOnlyScan(lookups[0]));
    EXPECT_TRUE(
        hasOperatorType(plan->getLastOperator().get(), planner::LogicalOperatorType::ACCUMULATE));
}

TEST_F(OptimizerTest, PlanUndirectedInnerJoin) {
    if (common::DEFAULT_EXTEND_DIRECTION != common::ExtendDirection::BOTH) {
        GTEST_SKIP();
    }
    auto query = "MATCH (a:person)-[e:knows]-(b:person) RETURN a.ID, b.ID;";
    auto encodedPlan = getEncodedPlan(query);
    // there should only be a single hash join in the plan
    ASSERT_TRUE((encodedPlan == "HJ(b._ID){E(b)S(a)}{S(b)}") ||
                (encodedPlan == "HJ(a._ID){E(a)S(b)}{S(a)}"));
}

TEST_F(OptimizerTest, SubqueryHint) {
    auto q1 = "MATCH (a:person) WITH * MATCH (a)-[e:knows]->(b:person) WHERE b.ID > 0 HINT (a JOIN "
              "e) JOIN b RETURN *;";
    ASSERT_STREQ(getEncodedPlan(q1).c_str(), "HJ(a._ID){S(a)}{HJ(b._ID){E(b)S(a)}{Filter()S(b)}}");
    auto q2 = "MATCH (a:person) WITH * MATCH (a)-[e:knows]->(b:person) WHERE b.ID > 0 HINT a JOIN "
              "(e JOIN b)RETURN *;";
    ASSERT_STREQ(getEncodedPlan(q2).c_str(), "HJ(a._ID){S(a)}{E(a)Filter()S(b)}");
    auto q3 = "MATCH (a:person) WITH * OPTIONAL MATCH (a)-[e:knows]->(b:person) WHERE b.ID > 0 "
              "HINT (a JOIN e) JOIN b RETURN *;";
    ASSERT_STREQ(getEncodedPlan(q3).c_str(), "HJ(a._ID){S(a)}{HJ(b._ID){E(b)S(a)}{Filter()S(b)}}");
    auto q4 = "MATCH (a:person) WITH * OPTIONAL MATCH (a)-[e:knows]->(b:person) WHERE b.ID > 0 "
              "HINT a JOIN (e JOIN b) RETURN *;";
    ASSERT_STREQ(getEncodedPlan(q4).c_str(), "HJ(a._ID){S(a)}{E(a)Filter()S(b)}");
    auto q5 = "MATCH (a:person) WHERE EXISTS { MATCH (a)-[e:knows]->(b:person) WHERE b.ID > 0 HINT "
              "(a JOIN e) JOIN b } RETURN *;";
    ASSERT_STREQ(getEncodedPlan(q5).c_str(),
        "Filter()HJ(a._ID){S(a)}{HJ(b._ID){E(b)S(a)}{Filter()S(b)}}");
    auto q6 = "MATCH (a:person) WHERE EXISTS { MATCH (a)-[e:knows]->(b:person) WHERE b.ID > 0 HINT "
              "a JOIN (e JOIN b) } RETURN *;";
    ASSERT_STREQ(getEncodedPlan(q6).c_str(), "Filter()HJ(a._ID){S(a)}{E(a)Filter()S(b)}");
}

TEST_F(OptimizerTest, CountRelTableOptimizer) {
#if defined(_WIN32)
    GTEST_SKIP() << "Windows can pick the reverse physical extend orientation for degree-count "
                    "plans, so this plan-shape test is nondeterministic there.";
#endif

    ASSERT_TRUE(conn->query("CREATE NODE TABLE opt_user(id INT64, PRIMARY KEY(id));")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE REL TABLE opt_follows(FROM opt_user TO opt_user, date DATE);")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:opt_user {id: 1});")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:opt_user {id: 2});")->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (a:opt_user), (b:opt_user) "
                            "WHERE a.id = 1 AND b.id = 2 "
                            "CREATE (a)-[:opt_follows {date: date('2020-01-01')}]->(b);")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (a:opt_user), (b:opt_user) "
                            "WHERE a.id = 2 AND b.id = 1 "
                            "CREATE (a)-[:opt_follows {date: date('2020-01-02')}]->(b);")
                    ->isSuccess());

    // Test that COUNT(*) over a single rel table is optimized to COUNT_REL_TABLE
    auto q1 = "MATCH (a:opt_user)-[e:opt_follows]->(b:opt_user) RETURN COUNT(*);";
    auto plan1 = getRoot(q1);
    ASSERT_TRUE(hasOperatorType(plan1->getLastOperator().get(),
        planner::LogicalOperatorType::COUNT_REL_TABLE));
    // Verify the query returns the correct result
    auto result1 = conn->query(q1);
    ASSERT_TRUE(result1->isSuccess());
    ASSERT_EQ(result1->getNumTuples(), 1);
    auto tuple1 = result1->getNext();
    ASSERT_EQ(tuple1->getValue(0)->getValue<int64_t>(), 2);

    // Test that COUNT(*) with GROUP BY is NOT optimized (has keys)
    auto q2 = "MATCH (a:opt_user)-[e:opt_follows]->(b:opt_user) RETURN a.id, COUNT(*);";
    auto plan2 = getRoot(q2);
    ASSERT_FALSE(hasOperatorType(plan2->getLastOperator().get(),
        planner::LogicalOperatorType::COUNT_REL_TABLE));

    // Test that COUNT(*) with WHERE clause is NOT optimized (has filter)
    auto q3 = "MATCH (a:opt_user)-[e:opt_follows]->(b:opt_user) WHERE a.id > 0 RETURN COUNT(*);";
    auto plan3 = getRoot(q3);
    ASSERT_FALSE(hasOperatorType(plan3->getLastOperator().get(),
        planner::LogicalOperatorType::COUNT_REL_TABLE));

    // Test that COUNT(DISTINCT ...) is NOT optimized
    auto q4 = "MATCH (a:opt_user)-[e:opt_follows]->(b:opt_user) RETURN COUNT(DISTINCT a);";
    auto plan4 = getRoot(q4);
    ASSERT_FALSE(hasOperatorType(plan4->getLastOperator().get(),
        planner::LogicalOperatorType::COUNT_REL_TABLE));

    // Test that COUNT(rel) over a full unfiltered rel scan is optimized to COUNT_REL_TABLE
    auto q5 = "MATCH (a:opt_user)-[e:opt_follows]->(b:opt_user) RETURN COUNT(e);";
    auto plan5 = getRoot(q5);
    ASSERT_TRUE(hasOperatorType(plan5->getLastOperator().get(),
        planner::LogicalOperatorType::COUNT_REL_TABLE));
    auto result5 = conn->query(q5);
    ASSERT_TRUE(result5->isSuccess());
    ASSERT_EQ(result5->getNumTuples(), 1);
    auto tuple5 = result5->getNext();
    ASSERT_EQ(tuple5->getValue(0)->getValue<int64_t>(), 2);

    // Test that COUNT(node) is NOT optimized by the rel-table fast path
    auto q6 = "MATCH (a:opt_user)-[e:opt_follows]->(b:opt_user) RETURN COUNT(a);";
    auto plan6 = getRoot(q6);
    ASSERT_FALSE(hasOperatorType(plan6->getLastOperator().get(),
        planner::LogicalOperatorType::COUNT_REL_TABLE));

    // Test that COUNT(rel property) is NOT optimized
    auto q7 = "MATCH (a:opt_user)-[e:opt_follows]->(b:opt_user) RETURN COUNT(e.date);";
    auto plan7 = getRoot(q7);
    ASSERT_FALSE(hasOperatorType(plan7->getLastOperator().get(),
        planner::LogicalOperatorType::COUNT_REL_TABLE));

    // length() of a path from a plain MATCH is a constant, so the filter folds away.
    auto qLength = "MATCH p = (a:opt_user)-[e:opt_follows]->(b:opt_user) WHERE length(p) = 1 "
                   "RETURN COUNT(*);";
    auto planLength = getRoot(qLength);
    ASSERT_TRUE(hasOperatorType(planLength->getLastOperator().get(),
        planner::LogicalOperatorType::COUNT_REL_TABLE));
    auto resultLength = conn->query(qLength);
    ASSERT_TRUE(resultLength->isSuccess());
    ASSERT_EQ(resultLength->getNext()->getValue(0)->getValue<int64_t>(), 2);

    // SUM(1) uses COUNT_REL_TABLE directly while preserving SUM's INT128 result type.
    auto qSumOne = "MATCH (a:opt_user)-[e:opt_follows]->(b:opt_user) RETURN SUM(1) AS total;";
    auto planSumOne = getRoot(qSumOne);
    ASSERT_EQ(planSumOne->getLastOperator()->getOperatorType(),
        planner::LogicalOperatorType::PROJECTION);
    ASSERT_EQ(planSumOne->getLastOperator()->getChild(0)->getOperatorType(),
        planner::LogicalOperatorType::COUNT_REL_TABLE);
    auto resultSumOne = conn->query(qSumOne);
    ASSERT_TRUE(resultSumOne->isSuccess());
    auto valueSumOne = resultSumOne->getNext()->getValue(0);
    ASSERT_EQ(valueSumOne->getDataType().getLogicalTypeID(), common::LogicalTypeID::INT128);
    ASSERT_EQ(valueSumOne->getValue<common::int128_t>(), common::int128_t{int64_t{2}});

    // Other integer constants use a single projection over the metadata count.
    auto qSumTen = "MATCH (a:opt_user)-[e:opt_follows]->(b:opt_user) RETURN SUM(10) AS total;";
    auto planSumTen = getRoot(qSumTen);
    ASSERT_EQ(planSumTen->getLastOperator()->getOperatorType(),
        planner::LogicalOperatorType::PROJECTION);
    ASSERT_EQ(planSumTen->getLastOperator()->getChild(0)->getOperatorType(),
        planner::LogicalOperatorType::PROJECTION);
    ASSERT_EQ(planSumTen->getLastOperator()->getChild(0)->getChild(0)->getOperatorType(),
        planner::LogicalOperatorType::COUNT_REL_TABLE);
    auto resultSumTen = conn->query(qSumTen);
    ASSERT_TRUE(resultSumTen->isSuccess());
    auto valueSumTen = resultSumTen->getNext()->getValue(0);
    ASSERT_EQ(valueSumTen->getDataType().getLogicalTypeID(), common::LogicalTypeID::INT128);
    ASSERT_EQ(valueSumTen->getValue<common::int128_t>(), common::int128_t{int64_t{20}});

    // Floating-point constants retain SUM's DOUBLE return type.
    auto qSumDouble = "MATCH (a:opt_user)-[e:opt_follows]->(b:opt_user) RETURN SUM(2.5) AS total;";
    auto planSumDouble = getRoot(qSumDouble);
    ASSERT_TRUE(hasOperatorType(planSumDouble->getLastOperator().get(),
        planner::LogicalOperatorType::COUNT_REL_TABLE));
    auto resultSumDouble = conn->query(qSumDouble);
    ASSERT_TRUE(resultSumDouble->isSuccess());
    auto valueSumDouble = resultSumDouble->getNext()->getValue(0);
    ASSERT_EQ(valueSumDouble->getDataType().getLogicalTypeID(), common::LogicalTypeID::DOUBLE);
    ASSERT_DOUBLE_EQ(valueSumDouble->getValue<double>(), 5.0);

    // Filters, grouping keys, and DISTINCT must keep the regular aggregate path.
    auto planSumWhere =
        getRoot("MATCH (a:opt_user)-[e:opt_follows]->(b:opt_user) WHERE a.id > 0 RETURN SUM(1);");
    ASSERT_FALSE(hasOperatorType(planSumWhere->getLastOperator().get(),
        planner::LogicalOperatorType::COUNT_REL_TABLE));
    auto planSumGroup =
        getRoot("MATCH (a:opt_user)-[e:opt_follows]->(b:opt_user) RETURN a.id, SUM(1);");
    ASSERT_FALSE(hasOperatorType(planSumGroup->getLastOperator().get(),
        planner::LogicalOperatorType::COUNT_REL_TABLE));
    auto planSumDistinct =
        getRoot("MATCH (a:opt_user)-[e:opt_follows]->(b:opt_user) RETURN SUM(DISTINCT 1);");
    ASSERT_FALSE(hasOperatorType(planSumDistinct->getLastOperator().get(),
        planner::LogicalOperatorType::COUNT_REL_TABLE));

    // A CSR-declared bound node with a primary-key equality filter must not route constant SUM
    // into the RelDegreeTable rewrite: that path writes the raw degree as INT64 and can neither
    // apply the constant multiplier nor preserve SUM's NULL-on-empty semantics. Data must be
    // inserted before the CSR declaration; mutations afterwards invalidate the rewrite gate.
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE opt_csr_user(id INT64, PRIMARY KEY(id));")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:opt_csr_user {id: 1});")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:opt_csr_user {id: 2});")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE REL TABLE opt_csr_follows(FROM opt_csr_user TO opt_csr_user);")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (a:opt_csr_user), (b:opt_csr_user) "
                            "WHERE a.id = 1 AND b.id = 2 "
                            "CREATE (a)-[:opt_csr_follows]->(b);")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("ALTER TABLE opt_csr_user SET SORTED BY (id ASC) CSR;")->isSuccess());
    auto planSumPkFilter = getRoot(
        "MATCH (a:opt_csr_user)-[e:opt_csr_follows]->(b:opt_csr_user) WHERE a.id = 1 RETURN "
        "SUM(2);");
    ASSERT_FALSE(hasOperatorType(planSumPkFilter->getLastOperator().get(),
        planner::LogicalOperatorType::REL_DEGREE_TABLE));
    auto resultSumPkFilter = conn->query(
        "MATCH (a:opt_csr_user)-[e:opt_csr_follows]->(b:opt_csr_user) WHERE a.id = 1 RETURN "
        "SUM(2) AS total;");
    ASSERT_TRUE(resultSumPkFilter->isSuccess());
    ASSERT_EQ(resultSumPkFilter->getNext()->getValue(0)->getValue<common::int128_t>(),
        common::int128_t{int64_t{2}});

    // SUM over an empty input is NULL, unlike COUNT(*) * c.

    // SUM over an empty input is NULL, unlike COUNT(*) * c. Verify both rewrite shapes preserve it.
    ASSERT_TRUE(
        conn->query("CREATE REL TABLE opt_empty_follows(FROM opt_user TO opt_user);")->isSuccess());
    for (auto expression : {"SUM(1)", "SUM(10)", "SUM(2.5)"}) {
        auto query = std::format("MATCH (a:opt_user)-[:opt_empty_follows]->(b:opt_user) RETURN {};",
            expression);
        auto plan = getRoot(query);
        ASSERT_TRUE(hasOperatorType(plan->getLastOperator().get(),
            planner::LogicalOperatorType::COUNT_REL_TABLE));
        auto result = conn->query(query);
        ASSERT_TRUE(result->isSuccess());
        ASSERT_TRUE(result->getNext()->getValue(0)->isNull());
    }

    // Test active-write degree queries over native rel tables.
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE opt_degree_user(id INT64, PRIMARY KEY(id));")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE REL TABLE opt_degree_follows(FROM opt_degree_user TO "
                            "opt_degree_user);")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:opt_degree_user {id: 0});")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:opt_degree_user {id: 1});")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:opt_degree_user {id: 2});")->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (a:opt_degree_user), (b:opt_degree_user) "
                            "WHERE a.id = 0 AND b.id = 1 "
                            "CREATE (a)-[:opt_degree_follows]->(b);")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (a:opt_degree_user), (b:opt_degree_user) "
                            "WHERE a.id = 0 AND b.id = 2 "
                            "CREATE (a)-[:opt_degree_follows]->(b);")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (a:opt_degree_user), (b:opt_degree_user) "
                            "WHERE a.id = 1 AND b.id = 2 "
                            "CREATE (a)-[:opt_degree_follows]->(b);")
                    ->isSuccess());

    auto qSortedOffset =
        "MATCH (a:opt_degree_user)-[:opt_degree_follows]->(b) WHERE a.id = 0 RETURN count(*);";
    auto planSortedOffsetBeforeAlter = getRoot(qSortedOffset);
    ASSERT_FALSE(hasOperatorType(planSortedOffsetBeforeAlter->getLastOperator().get(),
        planner::LogicalOperatorType::REL_DEGREE_TABLE));
    // A plain SORTED BY declaration (ascending primary key) without the CSR keyword relies only on
    // the old (incorrect) heuristic and must NOT trigger the offset-count rewrite.
    ASSERT_TRUE(conn->query("ALTER TABLE opt_degree_user SET SORTED BY (id ASC);")->isSuccess());
    auto planSortedOffsetNoCsr = getRoot(qSortedOffset);
    ASSERT_FALSE(hasOperatorType(planSortedOffsetNoCsr->getLastOperator().get(),
        planner::LogicalOperatorType::REL_DEGREE_TABLE));
    // Declaring CSR asserts primary_key == rowid, which is what gates the optimization.
    ASSERT_TRUE(
        conn->query("ALTER TABLE opt_degree_user SET SORTED BY (id ASC) CSR;")->isSuccess());
    auto planSortedOffset = getRoot(qSortedOffset);
    ASSERT_TRUE(hasOperatorType(planSortedOffset->getLastOperator().get(),
        planner::LogicalOperatorType::REL_DEGREE_TABLE));
    auto resultSortedOffset = conn->query(qSortedOffset);
    ASSERT_TRUE(resultSortedOffset->isSuccess());
    ASSERT_EQ(resultSortedOffset->getNext()->getValue(0)->getValue<int64_t>(), 2);
    auto resultSortedOffsetMissing = conn->query(
        "MATCH (a:opt_degree_user)-[:opt_degree_follows]->(b) WHERE a.id = 99 RETURN count(*);");
    ASSERT_TRUE(resultSortedOffsetMissing->isSuccess());
    ASSERT_EQ(resultSortedOffsetMissing->getNext()->getValue(0)->getValue<int64_t>(), 0);
    // The degree counts rows: a count of the neighbour is one (a guard that also holds without
    // the check), a count that skips NULLs is not.
    auto qSortedOffsetNbr =
        "MATCH (a:opt_degree_user)-[:opt_degree_follows]->(b) WHERE a.id = 0 RETURN count(b);";
    ASSERT_TRUE(hasOperatorType(getRoot(qSortedOffsetNbr)->getLastOperator().get(),
        planner::LogicalOperatorType::REL_DEGREE_TABLE));
    auto qSortedOffsetNullable = "MATCH (a:opt_degree_user)-[:opt_degree_follows]->(b) WHERE "
                                 "a.id = 0 RETURN count(CASE WHEN a.id > 3 THEN 1 END);";
    ASSERT_FALSE(hasOperatorType(getRoot(qSortedOffsetNullable)->getLastOperator().get(),
        planner::LogicalOperatorType::REL_DEGREE_TABLE));
    auto resultSortedOffsetNullable = conn->query(qSortedOffsetNullable);
    ASSERT_TRUE(resultSortedOffsetNullable->isSuccess());
    ASSERT_EQ(resultSortedOffsetNullable->getNext()->getValue(0)->getValue<int64_t>(), 0);

    ASSERT_TRUE(conn->query("CREATE NODE TABLE opt_sorted_user(id INT64, kind INT64, "
                            "PRIMARY KEY(id));")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("CREATE REL TABLE opt_sorted_follows(FROM opt_sorted_user TO "
                            "opt_sorted_user);")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:opt_sorted_user {id: 0, kind: 7});")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:opt_sorted_user {id: 1, kind: 6});")->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (a:opt_sorted_user), (b:opt_sorted_user) "
                            "WHERE a.id = 0 AND b.id = 1 "
                            "CREATE (a)-[:opt_sorted_follows]->(b);")
                    ->isSuccess());
    auto qCompositeSortedOffset =
        "MATCH (a:opt_sorted_user)-[:opt_sorted_follows]->(b) WHERE a.id = 0 RETURN count(*);";
    // Composite (non-CSR) sorted-by does not gate the offset-count rewrite, even when the leading
    // column is the primary key in ascending order: without the explicit CSR declaration the old
    // heuristic is not applied.
    ASSERT_TRUE(
        conn->query("ALTER TABLE opt_sorted_user SET SORTED BY (kind DESC, id ASC);")->isSuccess());
    auto planCompositeNonLeadingPK = getRoot(qCompositeSortedOffset);
    ASSERT_FALSE(hasOperatorType(planCompositeNonLeadingPK->getLastOperator().get(),
        planner::LogicalOperatorType::REL_DEGREE_TABLE));
    auto resultCompositeNonLeadingPK = conn->query(qCompositeSortedOffset);
    ASSERT_TRUE(resultCompositeNonLeadingPK->isSuccess());
    ASSERT_EQ(resultCompositeNonLeadingPK->getNext()->getValue(0)->getValue<int64_t>(), 1);
    ASSERT_TRUE(
        conn->query("ALTER TABLE opt_sorted_user SET SORTED BY (id ASC, kind DESC);")->isSuccess());
    auto planCompositeLeadingPK = getRoot(qCompositeSortedOffset);
    ASSERT_FALSE(hasOperatorType(planCompositeLeadingPK->getLastOperator().get(),
        planner::LogicalOperatorType::REL_DEGREE_TABLE));
    auto resultCompositeLeadingPK = conn->query(qCompositeSortedOffset);
    ASSERT_TRUE(resultCompositeLeadingPK->isSuccess());
    ASSERT_EQ(resultCompositeLeadingPK->getNext()->getValue(0)->getValue<int64_t>(), 1);
    // CSR is incompatible with composite sort keys: it requires a single ascending primary key.
    ASSERT_FALSE(conn->query("ALTER TABLE opt_sorted_user SET SORTED BY (id ASC, kind DESC) CSR;")
                     ->isSuccess());

    auto q8 = "MATCH (u:opt_degree_user)-[:opt_degree_follows]->(v) RETURN count(DISTINCT u.id);";
    auto plan8 = getRoot(q8);
    ASSERT_TRUE(hasOperatorType(plan8->getLastOperator().get(),
        planner::LogicalOperatorType::REL_DEGREE_TABLE));
    auto result8 = conn->query(q8);
    ASSERT_TRUE(result8->isSuccess());
    ASSERT_EQ(result8->getNext()->getValue(0)->getValue<int64_t>(), 2);
    auto q8InternalID =
        "MATCH (u:opt_degree_user)-[:opt_degree_follows]->(v) RETURN count(DISTINCT id(u));";
    ASSERT_TRUE(hasOperatorType(getRoot(q8InternalID)->getLastOperator().get(),
        planner::LogicalOperatorType::REL_DEGREE_TABLE));
    auto result8InternalID = conn->query(q8InternalID);
    ASSERT_TRUE(result8InternalID->isSuccess());
    ASSERT_EQ(result8InternalID->getNext()->getValue(0)->getValue<int64_t>(), 2);

    auto q9 = "MATCH (u:opt_degree_user)-[:opt_degree_follows]->(v) "
              "RETURN u.id, count(v) AS deg ORDER BY deg DESC LIMIT 2;";
    auto plan9 = getRoot(q9);
    ASSERT_TRUE(hasOperatorType(plan9->getLastOperator().get(),
        planner::LogicalOperatorType::REL_DEGREE_TABLE));
    auto result9 = conn->query(q9);
    ASSERT_TRUE(result9->isSuccess());
    auto tuple9a = result9->getNext();
    ASSERT_EQ(tuple9a->getValue(0)->getValue<int64_t>(), 0);
    ASSERT_EQ(tuple9a->getValue(1)->getValue<int64_t>(), 2);
    auto tuple9b = result9->getNext();
    ASSERT_EQ(tuple9b->getValue(0)->getValue<int64_t>(), 1);
    ASSERT_EQ(tuple9b->getValue(1)->getValue<int64_t>(), 1);

    auto q10 =
        "MATCH (a:opt_degree_user)<-[e:opt_degree_follows]-(b:opt_degree_user) RETURN COUNT(e);";
    auto plan10 = getRoot(q10);
    ASSERT_TRUE(hasOperatorType(plan10->getLastOperator().get(),
        planner::LogicalOperatorType::COUNT_REL_TABLE));
    auto result10 = conn->query(q10);
    ASSERT_TRUE(result10->isSuccess());
    ASSERT_EQ(result10->getNext()->getValue(0)->getValue<int64_t>(), 3);

    // Test that degree top-k and active bound count merge duplicate bound nodes across rel tables.
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE opt_multi_user(id INT64, PRIMARY KEY(id));")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE opt_multi_target(id INT64, PRIMARY KEY(id));")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE REL TABLE opt_multi(FROM opt_multi_user TO opt_multi_user, "
                            "FROM opt_multi_user TO opt_multi_target);")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:opt_multi_user {id: 0});")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:opt_multi_user {id: 1});")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:opt_multi_target {id: 0});")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:opt_multi_target {id: 1});")->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (a:opt_multi_user), (b:opt_multi_user) "
                            "WHERE a.id = 0 AND b.id = 1 CREATE (a)-[:opt_multi]->(b);")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (a:opt_multi_user), (b:opt_multi_target) "
                            "WHERE a.id = 0 AND b.id = 0 CREATE (a)-[:opt_multi]->(b);")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (a:opt_multi_user), (b:opt_multi_target) "
                            "WHERE a.id = 1 AND b.id = 1 CREATE (a)-[:opt_multi]->(b);")
                    ->isSuccess());
    // TOP_K_DEGREES writes raw storage offsets as the group key, so it requires the CSR
    // primary_key == rowid declaration (see #1031). Declare after loading: later mutations
    // invalidate it via the change-epoch gate.
    ASSERT_TRUE(conn->query("ALTER TABLE opt_multi_user SET SORTED BY (id ASC) CSR;")->isSuccess());
    auto q11 = "MATCH (u:opt_multi_user)-[:opt_multi]->(v) "
               "RETURN u.id, count(*) AS deg ORDER BY deg DESC LIMIT 2;";
    auto plan11 = getRoot(q11);
    ASSERT_TRUE(hasOperatorType(plan11->getLastOperator().get(),
        planner::LogicalOperatorType::REL_DEGREE_TABLE));
    auto result11 = conn->query(q11);
    ASSERT_TRUE(result11->isSuccess());
    auto tuple11a = result11->getNext();
    ASSERT_EQ(tuple11a->getValue(0)->getValue<int64_t>(), 0);
    ASSERT_EQ(tuple11a->getValue(1)->getValue<int64_t>(), 2);
    auto tuple11b = result11->getNext();
    ASSERT_EQ(tuple11b->getValue(0)->getValue<int64_t>(), 1);
    ASSERT_EQ(tuple11b->getValue(1)->getValue<int64_t>(), 1);

    auto q12 = "MATCH (u:opt_multi_user)-[:opt_multi]->(v) RETURN count(DISTINCT u.id);";
    auto plan12 = getRoot(q12);
    ASSERT_TRUE(hasOperatorType(plan12->getLastOperator().get(),
        planner::LogicalOperatorType::REL_DEGREE_TABLE));
    auto result12 = conn->query(q12);
    ASSERT_TRUE(result12->isSuccess());
    ASSERT_EQ(result12->getNext()->getValue(0)->getValue<int64_t>(), 2);

    // Mutating the node table invalidates the CSR invariant and the optimization is disregarded,
    // but the query still returns correct results through the non-optimized path.
    ASSERT_TRUE(conn->query("CREATE (:opt_degree_user {id: 3});")->isSuccess());
    auto planSortedOffsetAfterMutation = getRoot(qSortedOffset);
    ASSERT_FALSE(hasOperatorType(planSortedOffsetAfterMutation->getLastOperator().get(),
        planner::LogicalOperatorType::REL_DEGREE_TABLE));
    auto resultSortedOffsetAfterMutation = conn->query(qSortedOffset);
    ASSERT_TRUE(resultSortedOffsetAfterMutation->isSuccess());
    ASSERT_EQ(resultSortedOffsetAfterMutation->getNext()->getValue(0)->getValue<int64_t>(), 2);
    // The same mutation must invalidate the degree top-k rewrite, which shares the CSR gate.
    auto planTopKAfterMutation = getRoot(q9);
    ASSERT_FALSE(hasOperatorType(planTopKAfterMutation->getLastOperator().get(),
        planner::LogicalOperatorType::REL_DEGREE_TABLE));
    auto resultTopKAfterMutation = conn->query(q9);
    ASSERT_TRUE(resultTopKAfterMutation->isSuccess());
    ASSERT_EQ(resultTopKAfterMutation->getNext()->getValue(0)->getValue<int64_t>(), 0);

    // Regression test for #1031: a STRING primary key must never take the degree top-k
    // rewrite (offsets are not keys; writing one into a STRING vector segfaulted).
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE opt_str_user(id STRING, PRIMARY KEY(id));")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE REL TABLE opt_str_follows(FROM opt_str_user TO "
                            "opt_str_user);")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:opt_str_user {id: 'a'});")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:opt_str_user {id: 'b'});")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:opt_str_user {id: 'c'});")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:opt_str_user {id: 'd'});")->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (a:opt_str_user), (b:opt_str_user) "
                            "WHERE a.id = 'a' AND b.id = 'b' "
                            "CREATE (a)-[:opt_str_follows]->(b);")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (a:opt_str_user), (b:opt_str_user) "
                            "WHERE a.id = 'a' AND b.id = 'c' "
                            "CREATE (a)-[:opt_str_follows]->(b);")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (a:opt_str_user), (b:opt_str_user) "
                            "WHERE a.id = 'a' AND b.id = 'd' "
                            "CREATE (a)-[:opt_str_follows]->(b);")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (a:opt_str_user), (b:opt_str_user) "
                            "WHERE a.id = 'b' AND b.id = 'c' "
                            "CREATE (a)-[:opt_str_follows]->(b);")
                    ->isSuccess());
    auto qStrTopK = "MATCH (u:opt_str_user)-[:opt_str_follows]->(v) "
                    "RETURN u.id, count(*) AS deg ORDER BY deg DESC LIMIT 1;";
    auto planStrTopK = getRoot(qStrTopK);
    ASSERT_FALSE(hasOperatorType(planStrTopK->getLastOperator().get(),
        planner::LogicalOperatorType::REL_DEGREE_TABLE));
    auto resultStrTopK = conn->query(qStrTopK);
    ASSERT_TRUE(resultStrTopK->isSuccess());
    auto tupleStrTopK = resultStrTopK->getNext();
    ASSERT_EQ(tupleStrTopK->getValue(0)->getValue<std::string>(), "a");
    ASSERT_EQ(tupleStrTopK->getValue(1)->getValue<int64_t>(), 3);

    // A non-CSR INT primary key whose values differ from storage offsets must not rewrite
    // either: the fast path would silently return offsets instead of key values.
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE opt_gap_user(id INT64, PRIMARY KEY(id));")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE REL TABLE opt_gap_follows(FROM opt_gap_user TO "
                            "opt_gap_user);")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:opt_gap_user {id: 1000});")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:opt_gap_user {id: 1001});")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:opt_gap_user {id: 1002});")->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (a:opt_gap_user), (b:opt_gap_user) "
                            "WHERE a.id = 1001 AND b.id = 1000 "
                            "CREATE (a)-[:opt_gap_follows]->(b);")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (a:opt_gap_user), (b:opt_gap_user) "
                            "WHERE a.id = 1001 AND b.id = 1002 "
                            "CREATE (a)-[:opt_gap_follows]->(b);")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (a:opt_gap_user), (b:opt_gap_user) "
                            "WHERE a.id = 1000 AND b.id = 1002 "
                            "CREATE (a)-[:opt_gap_follows]->(b);")
                    ->isSuccess());
    auto qGapTopK = "MATCH (u:opt_gap_user)-[:opt_gap_follows]->(v) "
                    "RETURN u.id, count(*) AS deg ORDER BY deg DESC LIMIT 1;";
    auto planGapTopK = getRoot(qGapTopK);
    ASSERT_FALSE(hasOperatorType(planGapTopK->getLastOperator().get(),
        planner::LogicalOperatorType::REL_DEGREE_TABLE));
    auto resultGapTopK = conn->query(qGapTopK);
    ASSERT_TRUE(resultGapTopK->isSuccess());
    auto tupleGapTopK = resultGapTopK->getNext();
    ASSERT_EQ(tupleGapTopK->getValue(0)->getValue<int64_t>(), 1001);
    ASSERT_EQ(tupleGapTopK->getValue(1)->getValue<int64_t>(), 2);
}

TEST_F(OptimizerTest, CountExtendChainWithParameterIndexScan) {
    ASSERT_TRUE(conn->query("CREATE NODE TABLE ix_user(ID INT64, name STRING, PRIMARY KEY(ID));")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("CREATE REL TABLE ix_follows(FROM ix_user TO ix_user);")->isSuccess());
    ASSERT_TRUE(conn->query("UNWIND range(1, 10) AS i "
                            "CREATE (:ix_user {ID: i, name: 'n' + cast(i AS STRING)});")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (a:ix_user), (b:ix_user) WHERE b.ID = a.ID + 1 "
                            "CREATE (a)-[:ix_follows]->(b);")
                    ->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE ART INDEX ix_user_name FOR (u:ix_user) ON (u.name);")->isSuccess());
    auto unrestricted = "MATCH (u:ix_user)-[:ix_follows]->()-[:ix_follows]->() RETURN count(*);";
    ASSERT_TRUE(hasOperatorType(getRoot(unrestricted)->getLastOperator().get(),
        planner::LogicalOperatorType::COUNT_EXTEND_CHAIN));
    // Unlike a literal key, a parameter key adds no zone-map predicate to the index scan.
    auto prepared = conn->prepare("MATCH (u:ix_user)-[:ix_follows]->()-[:ix_follows]->() "
                                  "WHERE u.name = $name RETURN count(*);");
    auto result =
        conn->execute(prepared.get(), std::make_pair(std::string("name"), std::string("n1")));
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 1);
}

TEST_F(OptimizerTest, CountExtendChainStartsWhereStoredDirectionAllows) {
    for (auto query : {"CREATE NODE TABLE dir_a(id INT64 PRIMARY KEY);",
             "CREATE REL TABLE dir_k(FROM dir_a TO dir_a);",
             "CREATE REL TABLE dir_kf(FROM dir_a TO dir_a) WITH (storage_direction = 'fwd');",
             "UNWIND range(1, 4) AS i CREATE (:dir_a {id: i});",
             "MATCH (a:dir_a), (b:dir_a) WHERE a.id = 1 AND b.id IN [2, 3] "
             "CREATE (a)-[:dir_k]->(b);",
             "MATCH (a:dir_a), (b:dir_a) WHERE b.id = a.id + 1 CREATE (a)-[:dir_kf]->(b);"}) {
        ASSERT_TRUE(conn->query(query)->isSuccess()) << query;
    }
    auto check = [&](const std::string& pattern, bool chain, int64_t expected) {
        auto query = "MATCH " + pattern + " RETURN count(*);";
        EXPECT_EQ(hasOperatorType(getRoot(query)->getLastOperator().get(),
                      planner::LogicalOperatorType::COUNT_EXTEND_CHAIN),
            chain)
            << pattern;
        auto result = conn->query(query);
        ASSERT_TRUE(result->isSuccess()) << pattern << ": " << result->getErrorMessage();
        EXPECT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), expected) << pattern;
        auto exists = conn->query("MATCH " + pattern + " RETURN count(*) > 0;");
        ASSERT_TRUE(exists->isSuccess()) << pattern << ": " << exists->getErrorMessage();
        EXPECT_TRUE(exists->getNext()->getValue(0)->getValue<bool>()) << pattern;
    };
    // dir_kf can only be scanned from its source: the first two chains can only start at a, and
    // the third at neither end.
    check("(a:dir_a)-[:dir_kf]->(n:dir_a)<-[:dir_k]-(c:dir_a)", true, 2);
    check("(c:dir_a)-[:dir_k]->(n:dir_a)<-[:dir_kf]-(a:dir_a)", true, 2);
    check("(a:dir_a)-[:dir_kf]->(n:dir_a)<-[:dir_kf]-(c:dir_a)", false, 3);
    // On this data, existence checks plan the chain as one pipeline, whose extends reach the
    // chain rewrite in another order than the join plan's.
    for (auto query :
        {"CREATE NODE TABLE dir_b(id INT64 PRIMARY KEY);",
            "CREATE REL TABLE dir_bk(FROM dir_b TO dir_b);",
            "CREATE REL TABLE dir_bkf(FROM dir_b TO dir_b) WITH (storage_direction = 'fwd');",
            "UNWIND range(1, 3) AS i CREATE (:dir_b {id: i});",
            "MATCH (a:dir_b), (b:dir_b) WHERE a.id = 1 AND b.id IN [2, 3] "
            "CREATE (a)-[:dir_bk]->(b);",
            "MATCH (a:dir_b), (b:dir_b) WHERE a.id = 2 AND b.id = 3 CREATE (a)-[:dir_bkf]->(b);"}) {
        ASSERT_TRUE(conn->query(query)->isSuccess()) << query;
    }
    for (auto query :
        {"MATCH (a:dir_b)-[:dir_bk]->(n:dir_b)-[:dir_bkf]->(c:dir_b) RETURN count(*) > 0;",
            "RETURN EXISTS { MATCH (a:dir_b)-[:dir_bk]->(n:dir_b)-[:dir_bkf]->(c:dir_b) };"}) {
        auto result = conn->query(query);
        ASSERT_TRUE(result->isSuccess()) << query << ": " << result->getErrorMessage();
        EXPECT_TRUE(result->getNext()->getValue(0)->getValue<bool>()) << query;
    }
}

// CREATE INDEX refuses icebug-disk tables, but a database created before that check can hold an
// ART index on one. It is built from the table's node groups, not from its parquet rows, so filters
// on its column must still scan the table.
class IcebugDiskIndexTest : public StatsOptimizerTest {
public:
    void createUserTable() {
        const auto storage = TestHelper::appendLbugRootPath("dataset/demo-db/icebug-disk/");
        auto result = conn->query("CREATE NODE TABLE user(id INT32, name STRING, age INT64, "
                                  "PRIMARY KEY(id)) WITH (storage = '" +
                                  storage + "', format = 'icebug-disk');");
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    }

    // Adds the index the way a checkpointed catalog holds it, without the binder.
    void addArtIndex(const std::string& indexName, const std::string& propertyName,
        bool isPrimary) {
        auto* context = conn->getClientContext();
        ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
        auto* transaction = transaction::Transaction::Get(*context);
        auto* catalog = catalog::Catalog::Get(*context);
        auto* entry = catalog->getTableCatalogEntry(transaction, "user");
        const auto tableID = entry->getTableID();
        const auto& indexType = storage::ArtPrimaryKeyIndex::getIndexType().typeName;
        storage::IndexInfo indexInfo{indexName, indexType, tableID,
            {entry->getColumnID(propertyName)},
            {entry->getProperty(propertyName).getType().getPhysicalType()}, isPrimary,
            true /* isBuiltin */};
        getUserTable().buildIndexAndAdd(context,
            storage::ArtPrimaryKeyIndex::createNewIndex(std::move(indexInfo)));
        catalog->createIndex(transaction,
            std::make_unique<catalog::IndexCatalogEntry>(indexType, tableID, indexName,
                std::vector<common::property_id_t>{entry->getPropertyID(propertyName)},
                std::make_unique<catalog::BuiltinIndexAuxInfo>()),
            true /* skipLoggingToWAL */);
        ASSERT_TRUE(conn->query("COMMIT;")->isSuccess());
        assertIndexLoaded(indexName, isPrimary);
    }

    void assertIndexLoaded(const std::string& indexName, bool isPrimary) {
        auto& table = getUserTable();
        ASSERT_TRUE(database->getCatalog()->containsIndex(
            &transaction::DUMMY_CHECKPOINT_TRANSACTION, table.getTableID(), indexName));
        auto index = table.getIndex(indexName);
        ASSERT_TRUE(index.has_value());
        ASSERT_EQ(index.value()->isPrimary(), isPrimary);
        if (isPrimary) {
            ASSERT_EQ(table.tryGetPrimaryKeyIndex(), index.value());
        }
    }

    void reopen() {
        if (inMemMode) {
            return;
        }
        ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
        conn.reset();
        createDBAndConn();
    }

    void expectPlainScan(const std::string& query, std::vector<std::string> expected) {
        auto plan = getRoot(query);
        std::vector<planner::LogicalOperator*> scans;
        collectOperators(plan->getLastOperator().get(),
            planner::LogicalOperatorType::SCAN_NODE_TABLE, scans);
        ASSERT_EQ(scans.size(), 1u);
        ASSERT_EQ(scans[0]->constCast<planner::LogicalScanNodeTable>().getScanType(),
            planner::LogicalScanNodeTableType::SCAN);
        auto result = conn->query(query);
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        sortAndCheckTestResults(TestHelper::convertResultToString(*result), expected);
    }

private:
    storage::NodeTable& getUserTable() {
        auto* context = conn->getClientContext();
        auto tableID =
            catalog::Catalog::Get(*context)
                ->getTableCatalogEntry(&transaction::DUMMY_CHECKPOINT_TRANSACTION, "user")
                ->getTableID();
        return storage::StorageManager::Get(*context)
            ->getTable(tableID)
            ->cast<storage::NodeTable>();
    }
};

TEST_F(IcebugDiskIndexTest, EqualityIgnoresSecondaryIndex) {
    createUserTable();
    ASSERT_NO_FATAL_FAILURE(addArtIndex("user_name", "name", false /* isPrimary */));
    ASSERT_NO_FATAL_FAILURE(reopen());
    ASSERT_NO_FATAL_FAILURE(assertIndexLoaded("user_name", false /* isPrimary */));
    const std::string query = "MATCH (u:user) WHERE u.name = 'Karissa' RETURN u.id;";
    ASSERT_NO_FATAL_FAILURE(expectPlainScan(query, {"250"}));
    auto result = conn->query("DROP INDEX user.user_name;");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_NO_FATAL_FAILURE(expectPlainScan(query, {"250"}));
}

// Without the default hash index, an ART index on the key becomes the primary index, which range
// filters use.
TEST_F(IcebugDiskIndexTest, RangeIgnoresPrimaryIndex) {
    ASSERT_TRUE(conn->query("CALL enable_default_hash_index=false;")->isSuccess());
    createUserTable();
    ASSERT_NO_FATAL_FAILURE(addArtIndex("user_pk", "id", true /* isPrimary */));
    ASSERT_NO_FATAL_FAILURE(reopen());
    ASSERT_NO_FATAL_FAILURE(assertIndexLoaded("user_pk", true /* isPrimary */));
    ASSERT_NO_FATAL_FAILURE(expectPlainScan(
        "MATCH (u:user) WHERE u.id > CAST(100 AS INT32) RETURN u.id;", {"250", "300"}));
}

TEST_F(StatsOptimizerTest, FilterPushDownOrdersMostSelectivePredicateFirst) {
    ASSERT_TRUE(conn->query("CREATE NODE TABLE stats_node(id INT64, common INT64, rare INT64, "
                            "PRIMARY KEY(id));")
                    ->isSuccess());
    for (auto i = 0; i < 20; ++i) {
        auto result = conn->query(
            std::format("CREATE (:stats_node {{id: {}, common: {}, rare: {}}});", i, i % 2, i));
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    }
    ASSERT_TRUE(conn->query("ANALYZE stats_node;")->isSuccess());

    auto plan = getRoot("EXPLAIN LOGICAL MATCH (n:stats_node) "
                        "WHERE n.common = 1 AND n.rare = 7 "
                        "RETURN n.id;");
    auto* deepestFilter = getDeepestFilter(plan->getLastOperator().get());
    ASSERT_NE(nullptr, deepestFilter);
    ASSERT_NE(std::string::npos, deepestFilter->getPredicate()->toString().find("rare"));
}

TEST_F(StatsOptimizerTest, FilterPushDownOrdersMostSelectivePredicateFirst2) {
    // This test is similar to the previous one, but uses UNWIND instead of a loop
    ASSERT_TRUE(conn->query("CREATE NODE TABLE stats_node(id INT64, common INT64, rare INT64, "
                            "PRIMARY KEY(id));")
                    ->isSuccess());
    auto result = conn->query("UNWIND range(0, 19) AS i "
                              "CREATE (:stats_node {id: i, common: i % 2, rare: i});");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_TRUE(conn->query("ANALYZE stats_node;")->isSuccess());

    auto plan = getRoot("EXPLAIN LOGICAL MATCH (n:stats_node) "
                        "WHERE n.common = 1 AND n.rare = 7 "
                        "RETURN n.id;");
    auto* deepestFilter = getDeepestFilter(plan->getLastOperator().get());
    ASSERT_NE(nullptr, deepestFilter);
    ASSERT_NE(std::string::npos, deepestFilter->getPredicate()->toString().find("rare"));
}

// The rewrite trusts only a loaded primary-key index, and follows it being dropped or created.
TEST_F(StatsOptimizerTest, CountPrimaryKeyNeedsPrimaryKeyIndex) {
    for (const auto* statement : {"CREATE NODE TABLE indexed(id INT64, PRIMARY KEY(id));",
             "CALL enable_default_hash_index=false;",
             "CREATE NODE TABLE unindexed(id INT64, PRIMARY KEY(id));",
             "CALL enable_default_hash_index=true;",
             "CREATE REL TABLE link(FROM indexed TO indexed, FROM unindexed TO unindexed);"}) {
        auto result = conn->query(statement);
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    }
    auto scansKey = [&](const std::string& table) {
        auto plan = getRoot(
            "MATCH (a:" + table + ")-[:link]->(b:" + table + ") RETURN COUNT(DISTINCT b.id);");
        return OptimizerTest::scansNodeProperty(plan->getLastOperator().get(), "b", "id");
    };
    ASSERT_FALSE(scansKey("indexed"));
    ASSERT_TRUE(scansKey("unindexed"));

    for (const auto* statement : {"DROP INDEX indexed._PK;",
             "CREATE HASH INDEX unindexed_pk FOR (n:unindexed) ON (n.id);"}) {
        auto result = conn->query(statement);
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    }
    ASSERT_TRUE(scansKey("indexed"));
    ASSERT_FALSE(scansKey("unindexed"));
}

// A cached COUNT(pk) plan rebinds when its primary-key index is dropped or created. The
// built-in PK index lives in storage only, so its drop has no catalog entry of its own.
TEST_F(StatsOptimizerTest, CachedCountPrimaryKeyFollowsIndexDDL) {
    for (const auto* statement : {"CREATE NODE TABLE indexed(id INT64, PRIMARY KEY(id));",
             "CREATE REL TABLE link(FROM indexed TO indexed);",
             "UNWIND [1, 2, 3] AS i CREATE (:indexed {id: i});",
             "MATCH (a:indexed {id: 1}), (b:indexed) WHERE b.id > 1 CREATE (a)-[:link]->(b);"}) {
        auto result = conn->query(statement);
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    }
    auto prepared =
        conn->prepare("MATCH (a:indexed)-[:link]->(b:indexed) RETURN COUNT(DISTINCT b.id);");
    ASSERT_TRUE(prepared->isSuccess()) << prepared->getErrorMessage();
    auto executeAndScansKey = [&]() {
        auto result = conn->execute(prepared.get());
        EXPECT_TRUE(result->isSuccess()) << result->getErrorMessage();
        EXPECT_EQ(std::vector<std::string>{"2"}, TestHelper::convertResultToString(*result));
        auto cachedStatement =
            conn->getClientContext()->getCachedPreparedStatementManager().getCachedStatement(
                prepared->getName());
        return OptimizerTest::scansNodeProperty(
            cachedStatement->logicalPlan->getLastOperator().get(), "b", "id");
    };
    ASSERT_FALSE(executeAndScansKey());
    ASSERT_FALSE(executeAndScansKey());
    const auto planVersion = database->getCatalog()->getPlanVersion();
    ASSERT_TRUE(conn->query("DROP INDEX indexed._PK;")->isSuccess());
    ASSERT_EQ(planVersion + 1, database->getCatalog()->getPlanVersion());
    ASSERT_TRUE(executeAndScansKey());
    ASSERT_TRUE(
        conn->query("CREATE HASH INDEX indexed_pk FOR (n:indexed) ON (n.id);")->isSuccess());
    ASSERT_FALSE(executeAndScansKey());
}

// Table IDs repeat across databases: the attached Person shares ID 0 with the main table Local,
// whose primary-key index must not approve counting Person's internal IDs.
TEST_F(StatsOptimizerTest, CountPrimaryKeyKeepsAttachedTableKey) {
    auto attachedPath = TestHelper::getTempDBPathStr("CountPrimaryKeyKeepsAttachedTableKey.Src");
    {
        auto attachedDB = std::make_unique<main::Database>(attachedPath, main::SystemConfig());
        auto attachedConn = std::make_unique<main::Connection>(attachedDB.get());
        for (const auto* statement : {"CREATE NODE TABLE Person(name STRING, PRIMARY KEY(name));",
                 "CREATE REL TABLE Knows(FROM Person TO Person);"}) {
            auto result = attachedConn->query(statement);
            ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        }
    }
    auto run = [&](const std::string& statement) {
        auto result = conn->query(statement);
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    };
    auto scansKey = [&](const std::string& pattern) {
        auto plan = getRoot("MATCH " + pattern + " RETURN COUNT(DISTINCT b.name);");
        return OptimizerTest::scansNodeProperty(plan->getLastOperator().get(), "b", "name");
    };
    run("CREATE NODE TABLE Local(name STRING, PRIMARY KEY(name));");
    run("CREATE REL TABLE LocalKnows(FROM Local TO Local);");
    ASSERT_FALSE(scansKey("(a:Local)-[:LocalKnows]->(b:Local)"));
    run(std::format("ATTACH '{}' AS db1 (DBTYPE lbug);", attachedPath));
    ASSERT_TRUE(scansKey("(a:db1.Person)-[:db1.Knows]->(b:db1.Person)"));
    run("USE db1;");
    ASSERT_TRUE(scansKey("(a:Person)-[:Knows]->(b:Person)"));
}

TEST_F(StatsOptimizerTest, HashJoinCostIncludesEstimatedOutputCardinality) {
    auto leftOp = std::make_shared<planner::LogicalDummyScan>();
    leftOp->setCardinality(10);
    leftOp->computeFlatSchema();
    auto rightOp = std::make_shared<planner::LogicalDummyScan>();
    rightOp->setCardinality(10);
    rightOp->computeFlatSchema();

    auto leftPlan = planner::LogicalPlan();
    leftPlan.setLastOperator(leftOp);
    auto rightPlan = planner::LogicalPlan();
    rightPlan.setLastOperator(rightOp);

    auto joinKeys = binder::expression_vector{};
    const auto smallIntermediateCost =
        planner::CostModel::computeHashJoinCost(joinKeys, leftPlan, rightPlan, 5);
    const auto largeIntermediateCost =
        planner::CostModel::computeHashJoinCost(joinKeys, leftPlan, rightPlan, 500);
    ASSERT_LT(smallIntermediateCost, largeIntermediateCost);
}

TEST_F(OptimizerTest, RemoveUnnecessaryOrderByBeforeCountStar) {
    // Issue #720: ORDER BY before LIMIT and COUNT(*) should be removed since
    // COUNT(*) doesn't depend on ordering.
    //
    // Query: MATCH (n:person) WITH n ORDER BY n.ID LIMIT 5 RETURN count(*)
    // Expected plan: AGGREGATE -> PROJECTION -> LIMIT -> MULTIPLICITY_REDUCER -> ... (no ORDER BY)

    auto q1 = "MATCH (n:person) WITH n ORDER BY n.ID LIMIT 5 RETURN count(*)";
    auto plan1 = getRoot(q1);
    // After optimization, there should be no ORDER_BY operator
    ASSERT_FALSE(
        hasOperatorType(plan1->getLastOperator().get(), planner::LogicalOperatorType::ORDER_BY))
        << "ORDER BY should be removed before COUNT(*) aggregate";

    // Note: Cypher requires ORDER BY in WITH to be followed by SKIP/LIMIT,
    // so we can only test the common case with LIMIT here.

    // Sanity check: ORDER BY before COUNT(*) with GROUP BY should be kept
    // (the order influences which rows are grouped; the optimizer should not
    // remove it since the issue specifically targets aggregates without keys)
    auto q3 = "MATCH (n:person) WITH n ORDER BY n.ID LIMIT 5 RETURN n.isStudent, count(*)";
    auto plan3 = getRoot(q3);
    // With GROUP BY keys, ORDER BY might still be needed for LIMIT semantics
    // We don't assert on this — just verify we don't crash.
    ASSERT_TRUE(plan3 != nullptr);
}

TEST_F(OptimizerTest, KeepOrderByBeforeAggregateOfKeptRows) {
    // The ORDER BY decides which rows its LIMIT keeps, and these aggregates read them.
    for (auto query : {"MATCH (n:person) WITH n ORDER BY n.ID LIMIT 5 RETURN sum(n.age)",
             "MATCH (n:person) WITH n ORDER BY n.ID LIMIT 5 RETURN count(n.age)",
             "MATCH (n:person) WITH n ORDER BY n.ID LIMIT 5 RETURN count(*), collect(n.ID)",
             "MATCH (n:person) WITH n ORDER BY n.ID LIMIT 5 WHERE n.age > 30 RETURN count(*)"}) {
        auto plan = getRoot(query);
        ASSERT_TRUE(
            hasOperatorType(plan->getLastOperator().get(), planner::LogicalOperatorType::ORDER_BY))
            << query;
    }
}

TEST_F(OptimizerTest, RemoveUnnecessaryDistinctOnPrimaryKey) {
    // Issue #721: DISTINCT on a primary-key column should be removed since
    // the primary key is already unique.
    //
    // Expected plan: no DISTINCT operator

    // Test: DISTINCT on primary key (no alias — key stays PropertyExpression)
    auto q1 = "MATCH (n:person) RETURN DISTINCT n.ID";
    auto plan1 = getRoot(q1);
    ASSERT_FALSE(
        hasOperatorType(plan1->getLastOperator().get(), planner::LogicalOperatorType::DISTINCT))
        << "DISTINCT on primary key should be removed";
    // A removed DISTINCT leaves no FLATTEN, so the scan stays vectorized.
    ASSERT_FALSE(
        hasOperatorType(plan1->getLastOperator().get(), planner::LogicalOperatorType::FLATTEN));
    auto plan4 = getRoot("MATCH (n:person) WITH DISTINCT n.ID AS id RETURN count(*)");
    ASSERT_FALSE(
        hasOperatorType(plan4->getLastOperator().get(), planner::LogicalOperatorType::DISTINCT));
    ASSERT_FALSE(
        hasOperatorType(plan4->getLastOperator().get(), planner::LogicalOperatorType::FLATTEN));

    // Sanity check: DISTINCT on a non-primary-key column should be kept
    auto q2 = "MATCH (n:person) RETURN DISTINCT n.age";
    auto plan2 = getRoot(q2);
    ASSERT_TRUE(
        hasOperatorType(plan2->getLastOperator().get(), planner::LogicalOperatorType::DISTINCT))
        << "DISTINCT on non-primary-key column should be kept";

    // Sanity check: DISTINCT on a mix of PK and non-PK — the DISTINCT
    // is still redundant since the PK alone guarantees uniqueness, but
    // our optimizer only removes it when ALL (non-payload) keys are PKs.
    auto q3 = "MATCH (n:person) RETURN DISTINCT n.ID, n.age";
    auto plan3 = getRoot(q3);
    ASSERT_TRUE(plan3 != nullptr);
}

TEST_F(OptimizerTest, RemoveUnnecessaryDistinctRequiresFlatPlan) {
    // getRoot returns the optimized plan, so FactorizationRewriter has placed its flattens.
    auto plan = getRoot("MATCH (a:person)-[:knows]->(b:person) RETURN DISTINCT a.fName, b.fName");
    ASSERT_TRUE(
        hasOperatorType(plan->getLastOperator().get(), planner::LogicalOperatorType::FLATTEN));
    try {
        optimizer::RemoveUnnecessaryDistinctOptimizer().rewrite(plan.get());
        FAIL() << "the pass accepted a factorized plan";
    } catch (const common::InternalException& e) {
#if defined(RUNTIME_CHECKS) || !defined(NDEBUG)
        // The entry check reports it, not LogicalFlatten::computeFlatSchema further down.
        EXPECT_NE(std::string(e.what()).find("remove_unnecessary_distinct_optimizer.cpp"),
            std::string::npos)
            << e.what();
#endif
    }
}

TEST_F(OptimizerTest, CountPrimaryKeyReadsInternalID) {
    auto scansKey = [&](const std::string& aggregate) {
        auto plan = getRoot(
            "MATCH (p:person)-[:workAt]->(o:organisation) RETURN o.name, " + aggregate + ";");
        return scansNodeProperty(plan->getLastOperator().get(), "p", "ID");
    };
    // The control shows the helper sees p.ID when a scan reads it.
    ASSERT_TRUE(scansKey("MIN(p.ID)"));
    ASSERT_FALSE(scansKey("COUNT(DISTINCT p.ID)"));
    ASSERT_FALSE(scansKey("COUNT(p.ID)"));

    // Two labels can store the same key value as different nodes.
    auto multiLabel = getRoot("MATCH (n:person:organisation) RETURN COUNT(DISTINCT n.ID);");
    ASSERT_TRUE(scansNodeProperty(multiLabel->getLastOperator().get(), "n", "ID"));
}

TEST_F(OptimizerTest, CountReachableDistinctNodes) {
#if defined(_WIN32)
    GTEST_SKIP() << "Windows may pick a different recursive-extend plan shape for reachable-count "
                    "queries, so this plan-shape test is nondeterministic there.";
#endif
    // Build a small graph where count(distinct b) over a variable-length path is fully determined:
    //
    //   0 -> 1 -> 2 -> 3 -> 4 -> 5 -> 6
    //    \             ^--- (cycle 4 -> 1)
    //     \-> 4
    //
    // From node 0, count(distinct b) for [lo..up] ranges is verified below against the reference
    // (non-optimized) semantics.
    ASSERT_TRUE(conn->query("CREATE NODE TABLE rc_user(id INT64, PRIMARY KEY(id));")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE REL TABLE rc_follows(FROM rc_user TO rc_user);")->isSuccess());
    for (auto i = 0; i <= 6; ++i) {
        std::string q = std::format("CREATE (:rc_user {{id: {}}});", i);
        ASSERT_TRUE(conn->query(q)->isSuccess()) << q;
    }
    struct Edge {
        int64_t src;
        int64_t dst;
    };
    const std::vector<Edge> edges = {{0, 1}, {1, 2}, {2, 3}, {3, 4}, {0, 4}, {4, 5}, {5, 6},
        {4, 1}};
    for (const auto& [src, dst] : edges) {
        std::string q = std::format("MATCH (a:rc_user {{id: {}}}), (b:rc_user {{id: {}}}) "
                                    "CREATE (a)-[:rc_follows]->(b);",
            src, dst);
        ASSERT_TRUE(conn->query(q)->isSuccess()) << q;
    }
    // Declare the CSR invariant (primary_key == rowid) after all data is loaded so it is not
    // invalidated by subsequent node mutation.
    ASSERT_TRUE(conn->query("ALTER TABLE rc_user SET SORTED BY (id ASC) CSR;")->isSuccess());

    auto q1 =
        "MATCH (a:rc_user {id: 0})-[e:rc_follows*1..5]->(b:rc_user) RETURN count(distinct b);";
    auto plan1 = getRoot(q1);
    ASSERT_TRUE(hasOperatorType(plan1->getLastOperator().get(),
        planner::LogicalOperatorType::REACHABLE_COUNT))
        << "CSR-sorted source + count(distinct nbr) over a variable-length path should be "
           "rewritten "
           "to REACHABLE_COUNT";
    auto result1 = conn->query(q1);
    ASSERT_TRUE(result1->isSuccess());
    ASSERT_EQ(result1->getNext()->getValue(0)->getValue<int64_t>(), 6);

    auto checkRange = [&](const std::string& range, int64_t expected) {
        std::string q = std::format("MATCH (a:rc_user {{id: 0}})-[e:rc_follows*{}]->(b:rc_user) "
                                    "RETURN count(distinct b);",
            range);
        auto result = conn->query(q);
        ASSERT_TRUE(result->isSuccess()) << q;
        ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), expected) << q;
    };
    checkRange("1..5", 6);
    checkRange("2..4", 6);
    checkRange("3..4", 4);
    checkRange("4..4", 2);
    checkRange("3..3", 3);
    checkRange("0..2", 5);
    checkRange("1..1", 2);

    // Without the CSR declaration the rewrite must not fire, and the query must still be correct.
    ASSERT_TRUE(conn->query("CREATE NODE TABLE nc_user(id INT64, PRIMARY KEY(id));")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE REL TABLE nc_follows(FROM nc_user TO nc_user);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:nc_user {id: 0});")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:nc_user {id: 1});")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:nc_user {id: 2});")->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (a:nc_user {id: 0}), (b:nc_user {id: 1}) "
                            "CREATE (a)-[:nc_follows]->(b);")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (a:nc_user {id: 1}), (b:nc_user {id: 2}) "
                            "CREATE (a)-[:nc_follows]->(b);")
                    ->isSuccess());

    auto qNoCsr = "MATCH (a:nc_user {id: 0})-[e:nc_follows*1..2]->(b:nc_user) "
                  "RETURN count(distinct b);";
    auto planNoCsr = getRoot(qNoCsr);
    ASSERT_FALSE(hasOperatorType(planNoCsr->getLastOperator().get(),
        planner::LogicalOperatorType::REACHABLE_COUNT))
        << "Without CSR the reachable-count rewrite must not fire";
    auto resultNoCsr = conn->query(qNoCsr);
    ASSERT_TRUE(resultNoCsr->isSuccess());
    ASSERT_EQ(resultNoCsr->getNext()->getValue(0)->getValue<int64_t>(), 2);
}

TEST_F(OptimizerTest, GroupedReachableCount) {
#if defined(_WIN32)
    GTEST_SKIP() << "Windows may pick a different recursive-extend plan shape for grouped "
                    "reachable-count queries, so this plan-shape test is nondeterministic there.";
#endif
    // Grouped aggregate over a full-table variable-length path, including a self-loop (node
    // 0) so *0.. ranges also pin the length-0 row semantics:
    //
    //   0 -+-> 0 (self-loop)      active / score: 0:T/10, 1:F/20, 2:T/30, 3:F/40, 4:T/50
    //        |-> 1 -> 2 -+-> 3 -> 0
    //        \-> 2 -------+-> 4
    //
    // Hand-computed walks of length 0..2 ending at each node: 0:6, 1:4, 2:6, 3:4, 4:4.
    // Grouped by active: T(0,2,4) -> count 16, avg (6*10+6*30+4*50)/16 = 27.5;
    // F(1,3) -> count 8, avg (4*20+4*40)/8 = 30.0.
    ASSERT_TRUE(conn->query("CREATE NODE TABLE grc_n(id INT64, active BOOLEAN, score DOUBLE, "
                            "PRIMARY KEY(id));")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("CREATE REL TABLE grc_e(FROM grc_n TO grc_n);")->isSuccess());
    struct GrpcNode {
        int64_t id;
        bool active;
        double score;
    };
    const std::vector<GrpcNode> nodes = {{0, true, 10.0}, {1, false, 20.0}, {2, true, 30.0},
        {3, false, 40.0}, {4, true, 50.0}};
    for (const auto& node : nodes) {
        std::string q = std::format("CREATE (:grc_n {{id: {}, active: {}, score: {}}});", node.id,
            node.active ? "true" : "false", node.score);
        ASSERT_TRUE(conn->query(q)->isSuccess()) << q;
    }
    struct Edge {
        int64_t src;
        int64_t dst;
    };
    const std::vector<Edge> edges = {{0, 0}, {0, 1}, {0, 2}, {1, 2}, {2, 3}, {2, 4}, {3, 0}};
    for (const auto& [src, dst] : edges) {
        std::string q = std::format("MATCH (a:grc_n {{id: {}}}), (b:grc_n {{id: {}}}) "
                                    "CREATE (a)-[:grc_e]->(b);",
            src, dst);
        ASSERT_TRUE(conn->query(q)->isSuccess()) << q;
    }
    auto q1 = "MATCH (a:grc_n)-[e:grc_e*0..2]->(b:grc_n) RETURN b.active AS active, count(b) "
              "AS total, avg(b.score) AS avg_score ORDER BY total DESC, active;";
    auto plan1 = getRoot(q1);
    ASSERT_TRUE(hasOperatorType(plan1->getLastOperator().get(),
        planner::LogicalOperatorType::GROUPED_REACHABLE_COUNT))
        << "Grouped COUNT/AVG over a full-table variable-length path should be rewritten to "
           "GROUPED_REACHABLE_COUNT";
    auto result1 = conn->query(q1);
    ASSERT_TRUE(result1->isSuccess());
    ASSERT_TRUE(result1->hasNext());
    auto tuple1 = result1->getNext();
    ASSERT_EQ(tuple1->getValue(0)->getValue<bool>(), true);
    ASSERT_EQ(tuple1->getValue(1)->getValue<int64_t>(), 16);
    ASSERT_DOUBLE_EQ(tuple1->getValue(2)->getValue<double>(), 27.5);
    ASSERT_TRUE(result1->hasNext());
    auto tuple2 = result1->getNext();
    ASSERT_EQ(tuple2->getValue(0)->getValue<bool>(), false);
    ASSERT_EQ(tuple2->getValue(1)->getValue<int64_t>(), 8);
    ASSERT_DOUBLE_EQ(tuple2->getValue(2)->getValue<double>(), 30.0);
    ASSERT_FALSE(result1->hasNext());

    // COUNT(*) takes the same path.
    auto qCountStar = "MATCH (a:grc_n)-[e:grc_e*0..2]->(b:grc_n) RETURN b.active AS active, "
                      "count(*) AS total ORDER BY active;";
    ASSERT_TRUE(hasOperatorType(getRoot(qCountStar)->getLastOperator().get(),
        planner::LogicalOperatorType::GROUPED_REACHABLE_COUNT));
    auto resultCountStar = conn->query(qCountStar);
    ASSERT_TRUE(resultCountStar->isSuccess());
    ASSERT_EQ(resultCountStar->getNext()->getValue(1)->getValue<int64_t>(), 8);
    ASSERT_EQ(resultCountStar->getNext()->getValue(1)->getValue<int64_t>(), 16);

    // A zero lower bound is not required for the rewrite: *1..2 over the full table takes
    // the same path. Walk counts per end node (in-degrees + two-hop walks):
    // 0: 2+3, 1: 1+2, 2: 2+3, 3: 1+2, 4: 1+2, so active T(0,2,4) = 13 and F(1,3) = 6.
    auto qBounded = "MATCH (a:grc_n)-[:grc_e*1..2]->(b:grc_n) RETURN b.active AS active, "
                    "count(*) AS total ORDER BY total DESC;";
    ASSERT_TRUE(hasOperatorType(getRoot(qBounded)->getLastOperator().get(),
        planner::LogicalOperatorType::GROUPED_REACHABLE_COUNT));
    auto resultBounded = conn->query(qBounded);
    ASSERT_TRUE(resultBounded->isSuccess());
    ASSERT_TRUE(resultBounded->hasNext());
    auto boundedTuple1 = resultBounded->getNext();
    ASSERT_TRUE(boundedTuple1->getValue(0)->getValue<bool>()); // T (0, 2, 4)
    ASSERT_EQ(boundedTuple1->getValue(1)->getValue<int64_t>(), 13);
    ASSERT_TRUE(resultBounded->hasNext());
    auto boundedTuple2 = resultBounded->getNext();
    ASSERT_FALSE(boundedTuple2->getValue(0)->getValue<bool>()); // F (1, 3)
    ASSERT_EQ(boundedTuple2->getValue(1)->getValue<int64_t>(), 6);
    ASSERT_FALSE(resultBounded->hasNext());

    // High-cardinality grouping (one group per node) takes the same path: the walk counts
    // of length 0..2 per end node are 6, 4, 6, 4, 4 as computed above.
    auto qById = "MATCH (a:grc_n)-[:grc_e*0..2]->(b:grc_n) RETURN b.id AS id, count(*) AS total "
                 "ORDER BY id;";
    ASSERT_TRUE(hasOperatorType(getRoot(qById)->getLastOperator().get(),
        planner::LogicalOperatorType::GROUPED_REACHABLE_COUNT));
    auto resultById = conn->query(qById);
    ASSERT_TRUE(resultById->isSuccess());
    const std::vector<int64_t> expectedTotals = {6, 4, 6, 4, 4};
    for (auto i = 0u; i < expectedTotals.size(); ++i) {
        ASSERT_TRUE(resultById->hasNext()) << "row " << i;
        auto tuple = resultById->getNext();
        ASSERT_EQ(tuple->getValue(0)->getValue<int64_t>(), static_cast<int64_t>(i));
        ASSERT_EQ(tuple->getValue(1)->getValue<int64_t>(), expectedTotals[i]);
    }
    ASSERT_FALSE(resultById->hasNext());

    // The DP seeds the traversal from every visible source, so a predicate on the *source*
    // node `a` must keep the original plan rather than be silently ignored. Only the
    // active sources {0, 2, 4} contribute, giving 8 active and 4 inactive end-node rows.
    for (auto sourcePredicate : {
             "MATCH (a:grc_n)-[:grc_e*1..2]->(b:grc_n) WHERE a.active = true RETURN b.active, "
             "count(*);",
             "MATCH (a:grc_n {active: true})-[:grc_e*1..2]->(b:grc_n) RETURN b.active, count(*);",
             // A primary-key-pinned source becomes a PRIMARY_KEY_SCAN, not a full scan.
             "MATCH (a:grc_n {id: 0})-[:grc_e*1..2]->(b:grc_n) RETURN b.active, count(*);",
         }) {
        ASSERT_FALSE(hasOperatorType(getRoot(sourcePredicate)->getLastOperator().get(),
            planner::LogicalOperatorType::GROUPED_REACHABLE_COUNT))
            << sourcePredicate;
    }
    auto resultSourcePred = conn->query(
        "MATCH (a:grc_n)-[:grc_e*1..2]->(b:grc_n) WHERE a.active = true RETURN b.active AS "
        "active, count(*) AS total ORDER BY total DESC;");
    ASSERT_TRUE(resultSourcePred->isSuccess());
    ASSERT_TRUE(resultSourcePred->hasNext());
    auto sourceTuple1 = resultSourcePred->getNext();
    ASSERT_TRUE(sourceTuple1->getValue(0)->getValue<bool>());
    ASSERT_EQ(sourceTuple1->getValue(1)->getValue<int64_t>(), 8);
    ASSERT_TRUE(resultSourcePred->hasNext());
    auto sourceTuple2 = resultSourcePred->getNext();
    ASSERT_FALSE(sourceTuple2->getValue(0)->getValue<bool>());
    ASSERT_EQ(sourceTuple2->getValue(1)->getValue<int64_t>(), 4);
    ASSERT_FALSE(resultSourcePred->hasNext());

    // Anything else that re-shapes the rows between the recursion and the aggregate must
    // also keep the original plan -- including a predicate on the intermediate path nodes,
    // which a recursive comprehension can express and which lands in the recursion's own
    // node predicate (see hasNodePredicate()).
    for (auto reshaped : {
             "MATCH (a:grc_n)-[:grc_e*0..2]->(b:grc_n) WITH a, b LIMIT 3 RETURN b.active, "
             "count(*);",
             // A path-node predicate restricts the reachable set, so the walk counts no
             // longer reproduce the join's rows.
             "MATCH (a:grc_n)-[:grc_e*1..2 (r2, n | WHERE n.active)]->(b:grc_n) RETURN "
             "b.active, count(*);",
             // Non-walk semantics (shortest / trail / acyclic) do not enumerate every walk.
             "MATCH (a:grc_n)-[:grc_e*SHORTEST 1..2]->(b:grc_n) RETURN b.active, count(*);",
             "MATCH (a:grc_n)-[:grc_e*TRAIL 1..2]->(b:grc_n) RETURN b.active, count(*);",
             "MATCH (a:grc_n)-[:grc_e*ACYCLIC 1..2]->(b:grc_n) RETURN b.active, count(*);",
             "MATCH (a:grc_n)-[:grc_e*0..2]->(b:grc_n) RETURN b.active, count(DISTINCT b);",
             "MATCH (a:grc_n)-[:grc_e*0..2]->(b:grc_n) WHERE b.score > 15.0 RETURN b.active, "
             "count(b);",
             "MATCH (a:grc_n)-[:grc_e*0..2]->(b:grc_n) RETURN a.active, count(b);",
         }) {
        ASSERT_FALSE(hasOperatorType(getRoot(reshaped)->getLastOperator().get(),
            planner::LogicalOperatorType::GROUPED_REACHABLE_COUNT))
            << reshaped;
    }
    // A relationship predicate must also keep the original plan: the level DP has no
    // rel-predicate filtering (rel filtering happens at scan time), so counting over
    // the full table would silently ignore it (see #1127).
    ASSERT_TRUE(conn->query("CREATE REL TABLE grc_ew(FROM grc_n TO grc_n, w INT64);")->isSuccess());
    ASSERT_FALSE(hasOperatorType(
        getRoot("MATCH (a:grc_n)-[r:grc_ew*1..2 (r2, n | WHERE r2.w > 2)]->(b:grc_n) "
                "RETURN b.active, count(*);")
            ->getLastOperator()
            .get(),
        planner::LogicalOperatorType::GROUPED_REACHABLE_COUNT));
}

// Group keys of STRING type must be distinguished by their exact bytes: the group's
// serialized key is the concatenation of its key columns, so a NUL-terminated encoding
// would merge ("a\0", "b") with ("a", "\0b"). A NULL key must stay its own group too.
TEST_F(OptimizerTest, GroupedReachableCountStringAndNullKeys) {
#if defined(_WIN32)
    GTEST_SKIP() << "Windows may pick a different recursive-extend plan shape for grouped "
                    "reachable-count queries, so this plan-shape test is nondeterministic there.";
#endif
    // Nodes 0..3 with in-degrees 0, 1, 2, 3, so walks of length 0..1 ending at each node
    // number 1, 2, 3 and 4 -- all distinct, which lets each group be identified by its
    // count regardless of how NULLs and NUL bytes order.
    ASSERT_TRUE(conn->query("CREATE NODE TABLE grc3_n(id INT64, k1 STRING, k2 STRING, "
                            "score DOUBLE, PRIMARY KEY(id));")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("CREATE REL TABLE grc3_e(FROM grc3_n TO grc3_n);")->isSuccess());
    // Node 0 and node 1 collide under a NUL-terminated encoding of (k1, k2):
    // ("a\0", "b") and ("a", "\0b") both serialize to the bytes 'a' 00 00 'b' 00.
    // Node 3 leaves k1 unset so it is NULL.
    const std::vector<std::string> props = {"{id: 0, k1: 'a\\u0000', k2: 'b', score: 1.0}",
        "{id: 1, k1: 'a', k2: '\\u0000b', score: 2.0}", "{id: 2, k1: 'x', k2: 'y', score: 4.0}",
        "{id: 3, k2: 'z', score: 8.0}"};
    for (auto& p : props) {
        auto q = std::format("CREATE (:grc3_n {});", p);
        ASSERT_TRUE(conn->query(q)->isSuccess()) << q;
    }
    for (auto i = 0u; i < 4u; ++i) {
        for (auto j = 0u; j < 4u; ++j) {
            if (j <= i) {
                continue;
            }
            auto q = std::format("MATCH (a:grc3_n {{id: {}}}), (b:grc3_n {{id: {}}}) "
                                 "CREATE (a)-[:grc3_e]->(b);",
                i, j);
            ASSERT_TRUE(conn->query(q)->isSuccess()) << q;
        }
    }
    auto q = "MATCH (a:grc3_n)-[:grc3_e*0..1]->(b:grc3_n) RETURN b.k1 AS k1, b.k2 AS k2, "
             "count(*) AS total, avg(b.score) AS avg_score;";
    ASSERT_TRUE(hasOperatorType(getRoot(q)->getLastOperator().get(),
        planner::LogicalOperatorType::GROUPED_REACHABLE_COUNT));

    auto result = conn->query(q);
    ASSERT_TRUE(result->isSuccess());
    // Four groups: the NUL-bearing pair must not collapse into one, and the NULL key must
    // not collapse into any other.
    std::map<int64_t, std::pair<bool, double>> byCount;
    auto numRows = 0u;
    while (result->hasNext()) {
        auto tuple = result->getNext();
        auto total = tuple->getValue(2)->getValue<int64_t>();
        ASSERT_TRUE(total >= 1 && total <= 4) << total;
        byCount[total] = {tuple->getValue(0)->isNull(),
            tuple->getValue(3)->isNull() ? -1.0 : tuple->getValue(3)->getValue<double>()};
        numRows++;
    }
    ASSERT_EQ(numRows, 4u);
    ASSERT_EQ(byCount.size(), 4u); // counts must be 1, 2, 3 and 4 -- one per group
    ASSERT_EQ(byCount.at(1).second, 1.0);
    ASSERT_EQ(byCount.at(2).second, 2.0);
    ASSERT_EQ(byCount.at(3).second, 4.0);
    ASSERT_EQ(byCount.at(4).second, 8.0);
    ASSERT_FALSE(byCount.at(1).first); // k1 = "a\0"
    ASSERT_FALSE(byCount.at(2).first); // k1 = "a"
    ASSERT_TRUE(byCount.at(4).first);  // k1 = NULL

    // The NUL bytes really do survive the round trip, so the counts above are meaningful.
    auto probe = conn->query("MATCH (n:grc3_n) WHERE n.id = 0 RETURN n.k1;");
    ASSERT_TRUE(probe->isSuccess());
    ASSERT_TRUE(probe->hasNext());
    ASSERT_EQ(probe->getNext()->getValue(0)->getValue<std::string>(), std::string("a\x00", 2));
}

// Differential check: the rewritten plan must return exactly the rows the unoptimized plan
// does. Besides guarding the rewrite, this is the only coverage in this file that runs the
// variable-length path through the real RECURSIVE_EXTEND operator, so it also pins the
// length-0 walk semantics that PathsOutputWriter has to get right -- in particular the
// single length-0 row a self-reaching source contributes under a zero lower bound.
TEST_F(OptimizerTest, GroupedReachableCountMatchesUnoptimizedPlan) {
#if defined(_WIN32)
    GTEST_SKIP() << "Windows may pick a different recursive-extend plan shape for grouped "
                    "reachable-count queries, so this plan-shape test is nondeterministic there.";
#endif
    // Node 0 has a self-loop, so it reaches itself; 0 -> 1 -> 2 -> 3 -> 0 is a cycle. Node 4
    // and 5 are unreachable from the rest, and node 4 has a NULL score.
    ASSERT_TRUE(conn->query("CREATE NODE TABLE grc4_n(id INT64, active BOOLEAN, score DOUBLE, "
                            "PRIMARY KEY(id));")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("CREATE REL TABLE grc4_e(FROM grc4_n TO grc4_n);")->isSuccess());
    const std::vector<std::string> props = {"{id: 0, active: true, score: 1.0}",
        "{id: 1, active: false, score: 2.0}", "{id: 2, active: true, score: NULL}",
        "{id: 3, active: false, score: 4.0}", "{id: 4, active: true, score: 8.0}",
        "{id: 5, active: false, score: 16.0}"};
    for (auto& p : props) {
        auto q = std::format("CREATE (:grc4_n {});", p);
        ASSERT_TRUE(conn->query(q)->isSuccess()) << q;
    }
    const std::vector<std::pair<int, int>> edges = {{0, 0}, {0, 1}, {1, 2}, {2, 3}, {3, 0}, {3, 4}};
    for (auto& [src, dst] : edges) {
        auto q = std::format("MATCH (a:grc4_n {{id: {}}}), (b:grc4_n {{id: {}}}) "
                             "CREATE (a)-[:grc4_e]->(b);",
            src, dst);
        ASSERT_TRUE(conn->query(q)->isSuccess()) << q;
    }

    // Collects every row as a sorted vector of stringified values so the two plans can be
    // compared without depending on the engine's ordering of NULLs and booleans.
    auto collect = [this](const std::string& query) {
        auto result = conn->query(query);
        EXPECT_TRUE(result->isSuccess()) << query;
        std::vector<std::vector<std::string>> rows;
        while (result->hasNext()) {
            auto tuple = result->getNext();
            std::vector<std::string> row;
            for (auto i = 0u; i < tuple->len(); ++i) {
                row.push_back(
                    tuple->getValue(i)->isNull() ? "<null>" : tuple->getValue(i)->toString());
            }
            rows.push_back(std::move(row));
        }
        std::sort(rows.begin(), rows.end());
        return rows;
    };

    for (auto range : {"0..1", "0..2", "0..3", "1..2", "1..3", "2..2"}) {
        for (auto& projection : std::vector<std::string>{"b.active, count(*), avg(b.score)",
                 "b.id, count(*), avg(b.score)", "b.active, count(b), sum(b.score)"}) {
            auto q = std::format("MATCH (a:grc4_n)-[:grc4_e*{}]->(b:grc4_n) RETURN {};", range,
                projection);
            // Only assert that the fast path is available for the shapes it targets.
            if (projection == "b.active, count(*), avg(b.score)") {
                ASSERT_TRUE(hasOperatorType(getRoot(q)->getLastOperator().get(),
                    planner::LogicalOperatorType::GROUPED_REACHABLE_COUNT))
                    << q;
            }
            ASSERT_TRUE(conn->query("CALL enable_plan_optimizer=false")->isSuccess());
            auto unoptimized = collect(q);
            ASSERT_TRUE(conn->query("CALL enable_plan_optimizer=true")->isSuccess());
            auto optimized = collect(q);
            ASSERT_EQ(optimized, unoptimized) << q;
        }
    }
}

// A node of the second node group in createTwoNodeGroupGraph: past the forward rel data's last one.
static constexpr int64_t FAR_NODE = common::StorageConfig::NODE_GROUP_SIZE + 8;

// `node` gets two node groups' worth of rows (the second with 40), and `rel` the edges 1->2, 2->3,
// 1->3, 10->17, 10->FAR_NODE, 17->5 and 5->6. No node of the second group has an outgoing edge, so
// `rel`'s forward data has one node group, and the reachable counts expand nodes of the first group
// after FAR_NODE.
static void createTwoNodeGroupGraph(main::Connection& conn, const std::string& node,
    const std::string& rel, bool csr) {
    ASSERT_TRUE(conn.query(std::format("CREATE NODE TABLE {}(id INT64, PRIMARY KEY(id));", node))
                    ->isSuccess());
    ASSERT_TRUE(conn.query(std::format("UNWIND range(0, {}) AS i CREATE (:{} {{id: i}});",
                               common::StorageConfig::NODE_GROUP_SIZE + 39, node))
                    ->isSuccess());
    ASSERT_TRUE(conn.query(std::format("CREATE REL TABLE {}(FROM {} TO {});", rel, node, node))
                    ->isSuccess());
    const std::vector<std::pair<int64_t, int64_t>> edges = {{1, 2}, {2, 3}, {1, 3}, {10, 17},
        {10, FAR_NODE}, {17, 5}, {5, 6}};
    for (auto& [src, dst] : edges) {
        auto q = std::format("MATCH (a:{0} {{id: {2}}}), (b:{0} {{id: {3}}}) "
                             "CREATE (a)-[:{1}]->(b);",
            node, rel, src, dst);
        ASSERT_TRUE(conn.query(q)->isSuccess()) << q;
    }
    if (csr) {
        ASSERT_TRUE(conn.query(std::format("ALTER TABLE {} SET SORTED BY (id ASC) CSR;", node))
                        ->isSuccess());
    }
}

TEST_F(OptimizerTest, GroupedReachableCountPastLastRelNodeGroup) {
#if defined(_WIN32)
    GTEST_SKIP() << "Windows may pick a different recursive-extend plan shape for grouped "
                    "reachable-count queries, so this plan-shape test is nondeterministic there.";
#endif
    ASSERT_NO_FATAL_FAILURE(createTwoNodeGroupGraph(*conn, "grc5_n", "grc5_e", false /* csr */));
    auto q = "MATCH (a:grc5_n)-[:grc5_e*1..2]->(b:grc5_n) RETURN b.id, count(b) ORDER BY b.id;";
    ASSERT_TRUE(hasOperatorType(getRoot(q)->getLastOperator().get(),
        planner::LogicalOperatorType::GROUPED_REACHABLE_COUNT));
    auto result = conn->query(q);
    ASSERT_TRUE(result->isSuccess());
    // Walks ending at each node: 3 by 2->3, 1->3 and 1->2->3; 5 by 17->5 and 10->17->5; 6 by 5->6
    // and 17->5->6.
    const std::vector<std::pair<int64_t, int64_t>> expected = {{2, 1}, {3, 3}, {5, 2}, {6, 2},
        {17, 1}, {FAR_NODE, 1}};
    for (auto& [id, walks] : expected) {
        ASSERT_TRUE(result->hasNext());
        auto tuple = result->getNext();
        ASSERT_EQ(tuple->getValue(0)->getValue<int64_t>(), id);
        EXPECT_EQ(tuple->getValue(1)->getValue<int64_t>(), walks) << id;
    }
    EXPECT_FALSE(result->hasNext());
}

TEST_F(OptimizerTest, CountReachableDistinctNodesPastLastRelNodeGroup) {
#if defined(_WIN32)
    GTEST_SKIP() << "Windows may pick a different recursive-extend plan shape for reachable-count "
                    "queries, so this plan-shape test is nondeterministic there.";
#endif
    ASSERT_NO_FATAL_FAILURE(createTwoNodeGroupGraph(*conn, "rc2_n", "rc2_e", true /* csr */));
    auto q = "MATCH (a:rc2_n {id: 10})-[:rc2_e*1..3]->(b:rc2_n) RETURN count(distinct b);";
    ASSERT_TRUE(hasOperatorType(getRoot(q)->getLastOperator().get(),
        planner::LogicalOperatorType::REACHABLE_COUNT));
    auto result = conn->query(q);
    ASSERT_TRUE(result->isSuccess());
    // 17, FAR_NODE, 5 and 6. Whichever of 17 and FAR_NODE the search expands first, an expansion
    // of a first-group node follows FAR_NODE's.
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 4);
}

// The COUNT_ANTI_EDGE_CHAIN fast path walks the committed node-group grid and reads
// the CSR of native tables, so it must decline tables backed by another storage
// format.
//
// What is asserted here, and why: the rewrite only fires when the planner produces an
// INNER-over-MARK plan with the prefix chain rooted at the middle-node scan (see
// tryRewriteAntiEdgeChainCount). On a tiny fixture the join orderer never produces that
// shape — everything plans at cardinality 1 — so operator presence cannot be asserted
// deterministically here; firing itself was validated by hand on an LSQB-scale database.
// Instead these tests pin both sides of the storage gate directly: native tables satisfy
// the nativeness condition the fast path requires (and answer the query correctly),
// while icebug-disk tables fail it (and keep the regular plan).
class AntiEdgeChainStorageGateTest : public StatsOptimizerTest {
public:
    // The LSQB q9 shape the rewrite targets: two undirected hops either side of a middle
    // node, an anti-edge between the outer two, and a directed suffix hop into another
    // table. Mirrors test_files/lsqb/lsqb_queries.test with the demo-db schema.
    static constexpr const char* kAntiEdgeChainQuery =
        "EXPLAIN LOGICAL MATCH (u1:user)-[:follows]-(u2:user)-[:follows]-(u3:user)"
        "-[:livesin]->(c:city) "
        "WHERE NOT EXISTS {MATCH (u1)-[:follows]-(u3)} AND id(u1) <> id(u3) "
        "RETURN count(*);";
    // Same shape without the EXPLAIN prefix, for executing the query.
    static constexpr const char* kAntiEdgeChainCountQuery =
        "MATCH (u1:user)-[:follows]-(u2:user)-[:follows]-(u3:user)"
        "-[:livesin]->(c:city) "
        "WHERE NOT EXISTS {MATCH (u1)-[:follows]-(u3)} AND id(u1) <> id(u3) "
        "RETURN count(*);";

    void createIcebugDiskTables() {
        // The demo-db icebug-disk dataset carries exactly this schema.
        const std::string storage = TestHelper::appendLbugRootPath("dataset/demo-db/icebug-disk/");
        const std::string backing = " WITH (storage = '" + storage + "', format = 'icebug-disk');";
        const std::vector<std::string> ddl{
            "CREATE NODE TABLE city(id INT32, name STRING, population INT64, "
            "PRIMARY KEY(id))" +
                backing,
            "CREATE NODE TABLE user(id INT32, name STRING, age INT64, PRIMARY KEY(id))" + backing,
            "CREATE REL TABLE follows(FROM user TO user, since INT32)" + backing,
            "CREATE REL TABLE livesin(FROM user TO city)" + backing};
        for (const auto& statement : ddl) {
            auto result = conn->query(statement);
            ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        }
    }

    void createNativeTables() {
        const std::vector<std::string> ddl{
            "CREATE NODE TABLE city(id INT32, name STRING, population INT64, "
            "PRIMARY KEY(id));",
            "CREATE NODE TABLE user(id INT32, name STRING, age INT64, PRIMARY KEY(id));",
            "CREATE REL TABLE follows(FROM user TO user, since INT32);",
            "CREATE REL TABLE livesin(FROM user TO city);",
            "UNWIND range(0, 5) AS i CREATE (:user {id: i, name: 'u', age: i});",
            "UNWIND range(0, 2) AS i CREATE (:city {id: i, name: 'c', population: i});",
            "MATCH (x:user), (y:user) WHERE x.id + 1 = y.id "
            "CREATE (x)-[:follows {since: 2020}]->(y);",
            "MATCH (u:user), (c:city) WHERE u.id % 3 = c.id CREATE (u)-[:livesin]->(c);"};
        for (const auto& statement : ddl) {
            auto result = conn->query(statement);
            ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        }
    }

    // Pins the exact branch condition of isNativeNodeEntry / isNativeRelGroupEntry in
    // count_rel_table_optimizer.cpp for the tables under test.
    void assertNativeEntries() {
        auto* catalog = database->getCatalog();
        for (const char* table : {"user", "city"}) {
            const auto* entry =
                catalog->getTableCatalogEntry(&transaction::DUMMY_CHECKPOINT_TRANSACTION, table)
                    ->ptrCast<catalog::NodeTableCatalogEntry>();
            ASSERT_TRUE(entry->getStorage().empty()) << table;
            ASSERT_EQ(entry->getStorageFormat(), common::StorageFormat::NONE) << table;
        }
        for (const char* table : {"follows", "livesin"}) {
            const auto* entry =
                catalog->getTableCatalogEntry(&transaction::DUMMY_CHECKPOINT_TRANSACTION, table)
                    ->ptrCast<catalog::RelGroupCatalogEntry>();
            ASSERT_TRUE(entry->getStorage().empty()) << table;
            ASSERT_EQ(entry->getStorageFormat(), common::StorageFormat::NONE) << table;
        }
    }

    void assertNonNativeEntries() {
        auto* catalog = database->getCatalog();
        for (const char* table : {"user", "city"}) {
            const auto* entry =
                catalog->getTableCatalogEntry(&transaction::DUMMY_CHECKPOINT_TRANSACTION, table)
                    ->ptrCast<catalog::NodeTableCatalogEntry>();
            ASSERT_FALSE(entry->getStorage().empty() &&
                         entry->getStorageFormat() == common::StorageFormat::NONE)
                << table;
        }
        for (const char* table : {"follows", "livesin"}) {
            const auto* entry =
                catalog->getTableCatalogEntry(&transaction::DUMMY_CHECKPOINT_TRANSACTION, table)
                    ->ptrCast<catalog::RelGroupCatalogEntry>();
            ASSERT_FALSE(entry->getStorage().empty() &&
                         entry->getStorageFormat() == common::StorageFormat::NONE)
                << table;
        }
    }
};

TEST_F(AntiEdgeChainStorageGateTest, NativeTablesPassStorageGate) {
    createNativeTables();
    // Positive side of the gate: native tables satisfy the nativeness condition the fast
    // path requires, so the gate lets them through.
    assertNativeEntries();
    // The query over the fixture graph (user chain 0-1-...-5, one livesin city per user)
    // counts 8 undirected length-2 follows paths: no follows chord closes any of them, and
    // each contributes one suffix row.
    auto result = conn->query(kAntiEdgeChainCountQuery);
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 8);
}

TEST_F(AntiEdgeChainStorageGateTest, SkipsIcebugDiskTables) {
    createIcebugDiskTables();
    // Negative side of the gate: these tables fail the nativeness condition, so the fast
    // path must decline them. Asserting the precondition alongside the plan keeps this
    // test honest: it cannot pass by running against native tables by mistake.
    assertNonNativeEntries();
    auto plan = getRoot(kAntiEdgeChainQuery);
    ASSERT_FALSE(OptimizerTest::hasOperatorType(plan->getLastOperator().get(),
        planner::LogicalOperatorType::COUNT_ANTI_EDGE_CHAIN));
}

// Icebug-disk tables carry a default hash index that does not enforce the key of their files, so
// their key column may repeat a value.
TEST_F(AntiEdgeChainStorageGateTest, CountPrimaryKeyKeepsIcebugDiskKey) {
    createIcebugDiskTables();
    assertNonNativeEntries();
    auto plan = getRoot("MATCH (u:user)-[:follows]->(v:user) RETURN COUNT(DISTINCT v.id);");
    ASSERT_TRUE(OptimizerTest::scansNodeProperty(plan->getLastOperator().get(), "v", "id"));
}

TEST_F(AntiEdgeChainStorageGateTest, CountExistenceKeepsNullFilterOnIcebugDiskKey) {
    createIcebugDiskTables();
    assertNonNativeEntries();
    auto plan = getRoot("MATCH (u:user) RETURN count(u.id) > 0;");
    auto* filter = OptimizerTest::findFilter(plan->getLastOperator().get());
    ASSERT_NE(filter, nullptr);
    EXPECT_EQ(filter->getPredicate()->expressionType, common::ExpressionType::IS_NOT_NULL);
}

// Icebug-disk rows live in parquet files, not in native node groups. The planner must still see
// the real row count, and an equality on a column without statistics must get the default
// selectivity instead of keeping every row.
TEST_F(AntiEdgeChainStorageGateTest, IcebugDiskScanEstimatesUseParquetRowCount) {
    createIcebugDiskTables();
    auto plan = getRoot("MATCH (u:user) WHERE u.name = 'Adam' RETURN u.age;");
    std::vector<planner::LogicalOperator*> scans;
    collectOperators(plan->getLastOperator().get(), planner::LogicalOperatorType::SCAN_NODE_TABLE,
        scans);
    ASSERT_EQ(scans.size(), 1u);
    EXPECT_EQ(scans[0]->getCardinality(), 4u);
    auto* filter = OptimizerTest::findFilter(plan->getLastOperator().get());
    ASSERT_NE(filter, nullptr);
    // 4 rows at the default equality selectivity round up to 1; one assumed distinct value gives 4.
    EXPECT_EQ(filter->getCardinality(), 1u);
    // Without a distinct count, the groups are bounded by the input rows, not by one value.
    plan = getRoot("MATCH (u:user) RETURN u.name, count(*);");
    std::vector<planner::LogicalOperator*> aggregates;
    collectOperators(plan->getLastOperator().get(), planner::LogicalOperatorType::AGGREGATE,
        aggregates);
    ASSERT_EQ(aggregates.size(), 1u);
    EXPECT_EQ(aggregates[0]->getCardinality(), 4u);
}

// Icebug-disk CSR files are sorted by source node and keep no backward degrees. That direction
// must fall back to schema stats: an empty degree list read as "at most one edge per node" and
// made every backward extend look free.
TEST_F(AntiEdgeChainStorageGateTest, IcebugDiskBackwardDegreesFallBackToSchemaStats) {
    createIcebugDiskTables();
    getRoot("MATCH (u:user)-[:follows]->(v:user) RETURN v.name;");
    const auto* entry =
        database->getCatalog()
            ->getTableCatalogEntry(&transaction::DUMMY_CHECKPOINT_TRANSACTION, "follows")
            ->ptrCast<catalog::RelGroupCatalogEntry>();
    const auto stats = storage::StorageManager::Get(*conn->getClientContext())
                           ->getCachedPlannerTableStats(entry->getRelEntryInfos()[0].oid);
    ASSERT_TRUE(stats.has_value());
    const auto& fwd = stats->relDirectionStats[common::RelDirectionUtils::relDirectionToKeyIdx(
        common::RelDataDirection::FWD)];
    const auto& bwd = stats->relDirectionStats[common::RelDirectionUtils::relDirectionToKeyIdx(
        common::RelDataDirection::BWD)];
    ASSERT_TRUE(fwd.has_value());
    ASSERT_TRUE(bwd.has_value());
    // Measured from the indptr file: Adam follows two users, Karissa and Zhang one each.
    EXPECT_EQ(fwd->numActiveBoundNodes, 3u);
    EXPECT_EQ(fwd->maxDegree, 2u);
    EXPECT_EQ(bwd->numRows, 4u);
    EXPECT_EQ(bwd->numActiveBoundNodes, 0u);
    EXPECT_FALSE(bwd->boundKeysUnique);
}

// #1674: a filter on the source node must drive a forward extend. With every icebug-disk table
// estimated at one row, the planner scanned all target nodes, extended backward (which reads the
// whole rel file per batch of bound nodes) and joined the result with the filtered source.
TEST_F(AntiEdgeChainStorageGateTest, IcebugDiskExtendsForwardFromFilteredSource) {
    createIcebugDiskTables();
    auto plan =
        getRoot("MATCH (a:user {name: 'Adam'})-[f:follows]->(b:user) RETURN f.since, b.name;");
    std::vector<planner::LogicalOperator*> extends;
    collectOperators(plan->getLastOperator().get(), planner::LogicalOperatorType::EXTEND, extends);
    ASSERT_EQ(extends.size(), 1u);
    const auto& extend = extends[0]->constCast<planner::LogicalExtend>();
    EXPECT_EQ(extend.getBoundNode()->toString(), "a");
    EXPECT_EQ(extend.getDirection(), common::ExtendDirection::FWD);
}

// The second extend of (a)-[r1]->(b)-[r2]->(c) reads one b per r1, so parallel edges repeat b in
// its batch of bound nodes. Columnar rel scans key that batch by node offset and used to serve only
// the first position of a repeated node, dropping the rows of the others.
class IcebugDiskRepeatedBoundNodeTest : public StatsOptimizerTest {
public:
    void SetUp() override {
        StatsOptimizerTest::SetUp();
        // 0->1 and 1->3 each have three parallel e edges, so a batch repeats node 1 three times.
        for (const auto* query : {"CREATE NODE TABLE n(id INT64, PRIMARY KEY(id));",
                 "CREATE REL TABLE e(FROM n TO n, w INT64);",
                 "CREATE REL TABLE f(FROM n TO n, w INT64);",
                 "UNWIND range(0, 99) AS i CREATE (:n {id: i});",
                 "UNWIND [[0, 1, 1], [0, 1, 2], [0, 1, 3], [0, 2, 4], [1, 3, 5], [1, 3, 6], "
                 "[1, 3, 7], [2, 3, 8]] AS t MATCH (x:n {id: t[1]}), (y:n {id: t[2]}) "
                 "CREATE (x)-[:e {w: t[3]}]->(y);",
                 "UNWIND [[1, 2, 10], [2, 0, 11]] AS t MATCH (x:n {id: t[1]}), (y:n {id: t[2]}) "
                 "CREATE (x)-[:f {w: t[3]}]->(y);"}) {
            auto result = conn->query(query);
            ASSERT_TRUE(result->isSuccess()) << query << ": " << result->getErrorMessage();
        }
        const auto tempDir = TestHelper::getTempDir(getTestGroupAndName());
        std::filesystem::create_directories(tempDir);
        const auto exportDir = common::LocalFileSystem::joinPath(tempDir, "export");
        auto result = conn->query("EXPORT DATABASE '" + exportDir + "';");
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        icebugDB = std::make_unique<main::Database>(
            common::LocalFileSystem::joinPath(tempDir, "icebug.lbdb"));
        icebugConn = std::make_unique<main::Connection>(icebugDB.get());
        result = icebugConn->query(
            "IMPORT DATABASE '" + exportDir + "' (storage_format = 'icebug-disk');");
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        // The same e edges in the flat layout, read from the rels file the export also writes.
        result = icebugConn->query("CREATE REL TABLE ef(FROM n TO n, w INT64) WITH (storage = '" +
                                   common::LocalFileSystem::joinPath(exportDir, "rels_e.parquet") +
                                   "', format = 'icebug-disk');");
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    }

    void TearDown() override {
        icebugConn.reset();
        icebugDB.reset();
        StatsOptimizerTest::TearDown();
    }

    // The query must chain both extends; a hash join between them never repeats a bound node.
    // outerDirection pins which extend reads the repeated batch.
    void checkChainedTwoHop(const std::string& query, const std::vector<std::string>& expected,
        std::optional<common::ExtendDirection> outerDirection = std::nullopt) {
        auto plan = TestRunner::getLogicalPlan(query, *icebugConn);
        std::vector<planner::LogicalOperator*> extends;
        collectOperators(plan->getLastOperator().get(), planner::LogicalOperatorType::EXTEND,
            extends);
        ASSERT_EQ(extends.size(), 2u);
        ASSERT_TRUE(OptimizerTest::hasOperatorType(extends[0]->getChild(0).get(),
            planner::LogicalOperatorType::EXTEND));
        if (outerDirection.has_value()) {
            ASSERT_EQ(extends[0]->constCast<planner::LogicalExtend>().getDirection(),
                *outerDirection);
        }
        auto result = icebugConn->query(query);
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        EXPECT_EQ(TestHelper::convertResultToString(*result, true /* checkOutputOrder */),
            expected);
    }

    // r1 in {1, 2, 3} to node 1 times r2 in {5, 6, 7} to node 3, plus 0->2->3.
    const std::vector<std::string> twoHopOverE{"1|5", "1|6", "1|7", "2|5", "2|6", "2|7", "3|5",
        "3|6", "3|7", "4|8"};
    std::unique_ptr<main::Database> icebugDB;
    std::unique_ptr<main::Connection> icebugConn;
};

TEST_F(IcebugDiskRepeatedBoundNodeTest, ForwardExtendServesEveryRepeat) {
    checkChainedTwoHop("MATCH (a:n {id: 0})-[r1:e]->(b:n)-[r2:e]->(c:n) "
                       "RETURN r1.w, r2.w ORDER BY r1.w, r2.w;",
        twoHopOverE);
}

TEST_F(IcebugDiskRepeatedBoundNodeTest, BackwardExtendServesEveryRepeat) {
    checkChainedTwoHop("MATCH (a:n)-[r1:e]->(b:n)-[r2:e]->(c:n {id: 3}) "
                       "RETURN r1.w, r2.w ORDER BY r1.w, r2.w;",
        twoHopOverE);
}

TEST_F(IcebugDiskRepeatedBoundNodeTest, FlatLayoutForwardExtendServesEveryRepeat) {
    checkChainedTwoHop("MATCH (a:n {id: 0})-[r1:ef]->(b:n)-[r2:ef]->(c:n) "
                       "RETURN r1.w, r2.w ORDER BY r1.w, r2.w;",
        twoHopOverE);
}

TEST_F(IcebugDiskRepeatedBoundNodeTest, FlatLayoutBackwardExtendServesEveryRepeat) {
    checkChainedTwoHop("MATCH (a:n)-[r1:ef]->(b:n)-[r2:ef]->(c:n {id: 3}) "
                       "RETURN r1.w, r2.w ORDER BY r1.w, r2.w;",
        twoHopOverE);
}

// A multi-rel extend scans its tables one after another over the same batch, so the table that
// runs the rounds must leave the full batch for the next one.
TEST_F(IcebugDiskRepeatedBoundNodeTest, MultiRelForwardExtendServesEveryRepeatOfEachTable) {
    checkChainedTwoHop("MATCH (a:n {id: 0})-[r1:e]->(b:n)-[r2:e|f]->(c:n) "
                       "RETURN r1.w, r2.w ORDER BY r1.w, r2.w;",
        {"1|5", "1|6", "1|7", "1|10", "2|5", "2|6", "2|7", "2|10", "3|5", "3|6", "3|7", "3|10",
            "4|8", "4|11"},
        common::ExtendDirection::FWD);
}

TEST_F(IcebugDiskRepeatedBoundNodeTest, MultiRelBackwardExtendServesEveryRepeatOfEachTable) {
    checkChainedTwoHop("MATCH (a:n)-[r1:e|f]->(b:n)-[r2:e]->(c:n {id: 3}) "
                       "RETURN r1.w, r2.w ORDER BY r1.w, r2.w;",
        {"1|5", "1|6", "1|7", "2|5", "2|6", "2|7", "3|5", "3|6", "3|7", "4|8", "10|8"},
        common::ExtendDirection::BWD);
}

// Nested columns keep no distinct counts, so their estimates use the defaults instead of treating
// the column as holding a single value.
TEST_F(OptimizerTest, NestedColumnEstimatesWithoutDistinctCounts) {
    auto plan = getRoot("MATCH (a:person) WHERE a.usedNames = ['Aida'] RETURN a.ID");
    std::vector<planner::LogicalOperator*> scans;
    collectOperators(plan->getLastOperator().get(), planner::LogicalOperatorType::SCAN_NODE_TABLE,
        scans);
    ASSERT_EQ(scans.size(), 1u);
    const auto numPersons = scans[0]->getCardinality();
    ASSERT_GT(numPersons, 1u);
    ASSERT_LT(numPersons, 100u);
    auto* filter = findFilter(plan->getLastOperator().get());
    ASSERT_NE(filter, nullptr);
    // Fewer than 100 rows at the default equality selectivity round up to 1.
    EXPECT_EQ(filter->getCardinality(), 1u);
    plan = getRoot("MATCH (a:person) RETURN a.usedNames, count(*)");
    std::vector<planner::LogicalOperator*> aggregates;
    collectOperators(plan->getLastOperator().get(), planner::LogicalOperatorType::AGGREGATE,
        aggregates);
    ASSERT_EQ(aggregates.size(), 1u);
    EXPECT_EQ(aggregates[0]->getCardinality(), numPersons);
}

TEST_F(OptimizerTest, BoolFoldingCancelsDoubleNegationItProduces) {
    // The tautology folds away, leaving NOT(NOT(a.ID > 2)).
    auto plan = getRoot("MATCH (a:person) WHERE NOT ((a.age IS NULL OR a.age IS NOT NULL) AND "
                        "NOT a.ID > 2) RETURN a.ID");
    auto* filter = findFilter(plan->getLastOperator().get());
    ASSERT_NE(filter, nullptr);
    ASSERT_EQ(filter->getPredicate()->toString(), "GREATER_THAN(a.ID,2)");
}

TEST_F(OptimizerTest, BoolFoldingRefoldsUnderCancelledDoubleNegation) {
    // Under the outer NOT the NULL disjunct must stay; once NOT(NOT(...)) cancels, the filter may
    // drop it.
    auto plan = getRoot("MATCH (a:person) WHERE NOT ((a.age IS NULL OR a.age IS NOT NULL) AND "
                        "NOT (a.ID > 2 OR NULL)) RETURN a.ID");
    auto* filter = findFilter(plan->getLastOperator().get());
    ASSERT_NE(filter, nullptr);
    ASSERT_EQ(filter->getPredicate()->toString(), "GREATER_THAN(a.ID,2)");
}

TEST_F(OptimizerTest, BoolFoldingFindsTautologyAcrossNestedOrs) {
    auto plan = getRoot("MATCH (a:person) WHERE (a.age IS NULL OR a.ID > 2) OR a.age IS NOT NULL "
                        "RETURN a.ID");
    auto* root = plan->getLastOperator().get();
    ASSERT_FALSE(hasOperatorType(root, planner::LogicalOperatorType::FILTER));
    ASSERT_FALSE(hasOperatorType(root, planner::LogicalOperatorType::EMPTY_RESULT));
}

TEST_F(OptimizerTest, BoolFoldingFlattensAnOrItProduces) {
    // The double negation leaves (a.age IS NULL OR a.ID > 2), a tautology with the last operand.
    auto plan = getRoot("MATCH (a:person) WHERE NOT ((a.age IS NULL OR a.age IS NOT NULL) AND "
                        "NOT (a.age IS NULL OR a.ID > 2)) OR a.age IS NOT NULL RETURN a.ID");
    auto* root = plan->getLastOperator().get();
    ASSERT_FALSE(hasOperatorType(root, planner::LogicalOperatorType::FILTER));
    ASSERT_FALSE(hasOperatorType(root, planner::LogicalOperatorType::EMPTY_RESULT));
}

TEST_F(OptimizerTest, BoolFoldingFlattensAnAndItProduces) {
    // The double negation leaves (a.age IS NULL AND a.ID > 2), a contradiction with the next
    // conjunct; the OR keeps the planner from splitting the AND into separate filters.
    auto plan = getRoot("MATCH (a:person) WHERE (NOT ((a.age IS NULL OR a.age IS NOT NULL) AND "
                        "NOT (a.age IS NULL AND a.ID > 2)) AND a.age IS NOT NULL) OR a.age = 5 "
                        "RETURN a.ID");
    auto* filter = findFilter(plan->getLastOperator().get());
    ASSERT_NE(filter, nullptr);
    ASSERT_EQ(filter->getPredicate()->toString(), "EQUALS(a.age,5)");
}

TEST_F(OptimizerTest, BoolFoldingEliminatesContradictoryExistsAcrossWith) {
    // Regression test for issue #1923: contradictory EXISTS / NOT EXISTS predicates across
    // consecutive WITH clauses must collapse to EMPTY_RESULT and eliminate recursive path
    // enumeration.
    auto plan =
        getRoot("MATCH p0=(n0:person {ID: 0})-[:knows*1..16]-(n1:person) UNWIND range(0,1) AS s0 "
                "WITH n0, n1, s0 WHERE NOT EXISTS { MATCH (n0)-[:knows]->(sq:person) } "
                "WITH n0, n1, s0 WHERE EXISTS { MATCH (n0)-[:knows]->(sq:person) } "
                "WITH DISTINCT n1, n0, s0 "
                "WITH n1, n0, s0 WHERE EXISTS { MATCH (n0)-[:knows]->(sq:person) } "
                "MATCH (n0)-[:knows]->(n2:person) WHERE n2.ID >= 2 "
                "RETURN count(*) AS result");
    auto* root = plan->getLastOperator().get();
    EXPECT_TRUE(hasOperatorType(root, planner::LogicalOperatorType::EMPTY_RESULT));
    EXPECT_TRUE(hasOperatorType(root, planner::LogicalOperatorType::AGGREGATE));
    EXPECT_FALSE(hasOperatorType(root, planner::LogicalOperatorType::RECURSIVE_EXTEND));
    EXPECT_FALSE(hasOperatorType(root, planner::LogicalOperatorType::HASH_JOIN));
    EXPECT_FALSE(hasOperatorType(root, planner::LogicalOperatorType::SCAN_NODE_TABLE));
}

TEST_F(OptimizerTest, BoolFoldingEliminatesContradictoryExistsVariants) {
    auto collapsesToEmpty = [&](const std::string& query) {
        auto plan = getRoot(query);
        auto* root = plan->getLastOperator().get();
        return hasOperatorType(root, planner::LogicalOperatorType::EMPTY_RESULT) &&
               !hasOperatorType(root, planner::LogicalOperatorType::SCAN_NODE_TABLE) &&
               !hasOperatorType(root, planner::LogicalOperatorType::HASH_JOIN);
    };

    // Reversed order: EXISTS then NOT EXISTS.
    EXPECT_TRUE(collapsesToEmpty("MATCH (n0:person) "
                                 "WITH n0 WHERE EXISTS { MATCH (n0)-[:knows]->(sq:person) } "
                                 "WITH n0 WHERE NOT EXISTS { MATCH (n0)-[:knows]->(sq:person) } "
                                 "RETURN n0.ID"));
    // Different local variable name and reversed arrow syntax.
    EXPECT_TRUE(collapsesToEmpty("MATCH (n0:person) "
                                 "WITH n0 WHERE NOT EXISTS { MATCH (n0)-[:knows]->(sq:person) } "
                                 "WITH n0 WHERE EXISTS { MATCH (other:person)<-[:knows]-(n0) } "
                                 "RETURN n0.ID"));
    // Outer variable aliased across WITH.
    EXPECT_TRUE(collapsesToEmpty("MATCH (n0:person) "
                                 "WITH n0 WHERE NOT EXISTS { MATCH (n0)-[:knows]->(sq:person) } "
                                 "WITH n0 AS m0 WHERE EXISTS { MATCH (m0)-[:knows]->(x:person) } "
                                 "RETURN m0.ID"));
    // Same WHERE clause (split into separate FILTERs by planner).
    EXPECT_TRUE(collapsesToEmpty("MATCH (n0:person) "
                                 "WHERE NOT EXISTS { MATCH (n0)-[:knows]->(sq:person) } "
                                 "  AND EXISTS { MATCH (n0)-[:knows]->(other:person) } "
                                 "RETURN n0.ID"));
    // Uncorrelated EXISTS / NOT EXISTS across WITH.
    EXPECT_TRUE(
        collapsesToEmpty("MATCH (n0:person) "
                         "WITH n0 WHERE NOT EXISTS { MATCH (a:person)-[:knows]->(b:person) } "
                         "WITH n0 WHERE EXISTS { MATCH (x:person)-[:knows]->(y:person) } "
                         "RETURN n0.ID"));
    // Equivalent inner WHERE predicates with reversed comparison.
    EXPECT_TRUE(collapsesToEmpty(
        "MATCH (n0:person) "
        "WITH n0 WHERE NOT EXISTS { MATCH (n0)-[:knows]->(sq:person) WHERE sq.age > 20 } "
        "WITH n0 WHERE EXISTS { MATCH (n0)-[:knows]->(x:person) WHERE 20 < x.age } "
        "RETURN n0.ID"));
    // Regular contradictory predicate with literal across WITH.
    EXPECT_TRUE(collapsesToEmpty("MATCH (n0:person) "
                                 "WITH n0 WHERE n0.age > 20 "
                                 "WITH n0 WHERE NOT (n0.age > 20) "
                                 "RETURN n0.ID"));
    // Contradictory EXISTS inside OR folds away, leaving the remaining disjunct.
    auto orPlan = getRoot("MATCH (a:person) "
                          "WHERE (NOT EXISTS { MATCH (a)-[:knows]->(sq:person) } "
                          "       AND EXISTS { MATCH (a)-[:knows]->(other:person) }) OR a.age = 30 "
                          "RETURN a.ID");
    auto* orFilter = findFilter(orPlan->getLastOperator().get());
    ASSERT_NE(orFilter, nullptr);
    EXPECT_EQ(orFilter->getPredicate()->toString(), "EQUALS(a.age,30)");
}

TEST_F(OptimizerTest, BoolFoldingPreservesNonContradictoryExists) {
    auto hasEmpty = [&](const std::string& query) {
        auto plan = getRoot(query);
        return hasOperatorType(plan->getLastOperator().get(),
            planner::LogicalOperatorType::EMPTY_RESULT);
    };

    // Shadowing WITH b AS a binds a different outer variable despite identical raw text.
    EXPECT_FALSE(hasEmpty("MATCH (a:person), (b:person) "
                          "WITH a, b WHERE NOT EXISTS { MATCH (a)-[:knows]->(sq:person) } "
                          "WITH b AS a WHERE EXISTS { MATCH (a)-[:knows]->(sq:person) } "
                          "RETURN a.ID"));
    // Opposite edge direction is not equivalent.
    EXPECT_FALSE(hasEmpty("MATCH (a:person) "
                          "WITH a WHERE NOT EXISTS { MATCH (a)-[:knows]->(sq:person) } "
                          "WITH a WHERE EXISTS { MATCH (a)<-[:knows]-(sq:person) } "
                          "RETURN a.ID"));
    // Different inner WHERE predicate is not equivalent.
    EXPECT_FALSE(
        hasEmpty("MATCH (a:person) "
                 "WITH a WHERE NOT EXISTS { MATCH (a)-[:knows]->(sq:person) WHERE sq.age > 20 } "
                 "WITH a WHERE EXISTS { MATCH (a)-[:knows]->(sq:person) WHERE sq.age > 30 } "
                 "RETURN a.ID"));
    // Dropped outer variable reused as a fresh local variable in a later WITH.
    EXPECT_FALSE(hasEmpty("MATCH (a:person), (b:person) "
                          "WITH a, b WHERE NOT EXISTS { MATCH (a)-[:knows]->(sq:person) } "
                          "WITH b WHERE EXISTS { MATCH (a:person)-[:knows]->(sq:person) } "
                          "RETURN b.ID"));
    // Projected correlated EXISTS (with outer variable dropped) vs uncorrelated EXISTS.
    EXPECT_FALSE(hasEmpty("MATCH (a:person), (b:person) "
                          "WITH a, b, EXISTS { MATCH (a)-[:knows]->(sq:person) } AS e "
                          "WITH b, e WHERE NOT e "
                          "WITH b, e WHERE EXISTS { MATCH (x:person)-[:knows]->(y:person) } "
                          "RETURN b.ID"));
    // Ungrouped aggregate clears facts (count(*) produces 1 row even over 0 rows).
    EXPECT_FALSE(hasEmpty("MATCH (a:person) WHERE NOT EXISTS { MATCH (x:person) } "
                          "WITH count(*) AS c WHERE EXISTS { MATCH (x:person) } "
                          "RETURN c"));
    // OPTIONAL MATCH clears facts (fabricates a NULL row on empty match).
    EXPECT_FALSE(hasEmpty("OPTIONAL MATCH (a:person) WHERE NOT EXISTS { MATCH (x:person) } "
                          "WITH a WHERE EXISTS { MATCH (x:person) } "
                          "RETURN count(*)"));
    // Volatile predicate inside EXISTS must not be treated as deterministic.
    EXPECT_FALSE(
        hasEmpty("MATCH (a:person) "
                 "WITH a WHERE NOT EXISTS { MATCH (a)-[:knows]->(sq:person) WHERE random() > 0.5 } "
                 "WITH a WHERE EXISTS { MATCH (a)-[:knows]->(sq:person) WHERE random() > 0.5 } "
                 "RETURN a.ID"));
    // Write before contradictory EXISTS must not be discarded.
    EXPECT_FALSE(hasEmpty("CREATE (a:person {ID: 9999}) "
                          "WITH a WHERE NOT EXISTS { MATCH (a)-[:knows]->(sq:person) } "
                          "WITH a WHERE EXISTS { MATCH (a)-[:knows]->(sq:person) } "
                          "RETURN a.ID"));
}

// MERGE keeps its dedup only where it drops the repeated rows anyway: rows with nothing besides the
// keys, or a relationship MERGE at the plan root (not under EXPLAIN, which becomes the root).
TEST_F(OptimizerTest, UnwindDedupOnlyWhereMergeDropsTheRows) {
    ASSERT_TRUE(conn->query("CREATE NODE TABLE DedupA(id INT64 PRIMARY KEY);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE REL TABLE DedupR(FROM DedupA TO DedupA);")->isSuccess());
    auto hasDedup = [&](const std::string& query) {
        return hasOperatorType(getRoot(query)->getLastOperator().get(),
            planner::LogicalOperatorType::UNWIND_DEDUPLICATE);
    };
    EXPECT_TRUE(hasDedup("UNWIND [1, 1] AS i MERGE (a:DedupA {id: i})"));
    EXPECT_FALSE(hasDedup("UNWIND [{id: 1, v: 'x'}, {id: 1, v: 'y'}] AS r "
                          "WITH r.id AS id, r.v AS v MERGE (a:DedupA {id: id}) RETURN v"));
    EXPECT_TRUE(hasDedup("UNWIND [{s: 1, d: 2}, {s: 1, d: 2}] AS r WITH r.s AS s, r.d AS d "
                         "MATCH (a:DedupA {id: s}), (b:DedupA {id: d}) MERGE (a)-[:DedupR]->(b)"));
}

// The two fork arms (p->x->z and p->y->w) have different cardinalities, but without
// ANALYZE stats the cost model ties. Join enumeration iterates over unordered_set /
// unordered_map (getRelNbrPositions, getNbrSubgraphs, DPLevel maps), whose order varies
// with the STL (libstdc++ vs libc++ vs MSVC). All valid single-chain interleavings
// (x before z, y before w) are therefore observed across platforms, e.g. Linux gives
// E(z)E(w)E(x)E(y), macOS E(z)E(w)E(y)E(x), Windows E(z)E(x)E(w)E(y). Assert the
// shape (one linear extend chain, no HJ/CP/Intersect) and the arm dependencies
// instead of one exact string.
static void expectSingleForkExtendChain(const std::string& encodedPlan, bool expectFilter) {
    EXPECT_TRUE(encodedPlan.find("HJ(") == std::string::npos) << encodedPlan;
    EXPECT_TRUE(encodedPlan.find("CP()") == std::string::npos) << encodedPlan;
    EXPECT_TRUE(encodedPlan.find("I(") == std::string::npos) << encodedPlan;
    auto countOccurrences = [](const std::string& haystack, const std::string& needle) {
        size_t count = 0;
        for (size_t pos = haystack.find(needle); pos != std::string::npos;
             pos = haystack.find(needle, pos + 1)) {
            ++count;
        }
        return count;
    };
    EXPECT_EQ(countOccurrences(encodedPlan, "E("), 4u) << encodedPlan;
    EXPECT_TRUE(encodedPlan.find("IndexScan(p)") != std::string::npos) << encodedPlan;
    if (expectFilter) {
        EXPECT_EQ(countOccurrences(encodedPlan, "Filter()"), 1u) << encodedPlan;
    } else {
        EXPECT_EQ(countOccurrences(encodedPlan, "Filter()"), 0u) << encodedPlan;
    }
    // In the top-down encoding, an outer extend appears earlier, so x->z becomes
    // pos(E(z)) < pos(E(x)) and y->w becomes pos(E(w)) < pos(E(y)).
    const auto posX = encodedPlan.find("E(x)");
    const auto posY = encodedPlan.find("E(y)");
    const auto posZ = encodedPlan.find("E(z)");
    const auto posW = encodedPlan.find("E(w)");
    EXPECT_TRUE(posX != std::string::npos && posY != std::string::npos &&
                posZ != std::string::npos && posW != std::string::npos)
        << encodedPlan;
    if (posX != std::string::npos && posZ != std::string::npos) {
        EXPECT_LT(posZ, posX) << encodedPlan;
    }
    if (posY != std::string::npos && posW != std::string::npos) {
        EXPECT_LT(posW, posY) << encodedPlan;
    }
}

// match/fork_extend.test covers restoring a bound batch only while the fork keeps plans like these:
// the last extend reads a chunk produced further down than its child.
TEST_F(OptimizerTest, ForkArmsPlannedAsOneExtendChain) {
    for (const auto* statement : {
             "CREATE NODE TABLE P(id INT64 PRIMARY KEY);",
             "CREATE NODE TABLE X(id INT64 PRIMARY KEY);",
             "CREATE NODE TABLE Y(id INT64 PRIMARY KEY);",
             "CREATE NODE TABLE Z(id INT64 PRIMARY KEY);",
             "CREATE NODE TABLE W(id INT64 PRIMARY KEY);",
             "CREATE REL TABLE p_x(FROM P TO X, w INT64);",
             "CREATE REL TABLE p_y(FROM P TO Y, w INT64);",
             "CREATE REL TABLE x_z(FROM X TO Z);",
             "CREATE REL TABLE y_w(FROM Y TO W);",
             "CREATE (:P {id: 1});",
             "UNWIND range(1, 4) AS i CREATE (:X {id: i}), (:Z {id: i});",
             "UNWIND range(1, 6) AS i CREATE (:Y {id: i}), (:W {id: i});",
             "MATCH (p:P), (x:X) CREATE (p)-[:p_x {w: x.id}]->(x);",
             "MATCH (p:P), (y:Y) CREATE (p)-[:p_y {w: y.id}]->(y);",
             "MATCH (x:X), (z:Z) WHERE x.id = z.id CREATE (x)-[:x_z]->(z);",
             "MATCH (y:Y), (w:W) WHERE y.id = w.id CREATE (y)-[:y_w]->(w);",
         }) {
        ASSERT_TRUE(conn->query(statement)->isSuccess()) << statement;
    }
    auto query = "MATCH (p:P {id: 1})-[:p_x]->(x:X)-[:x_z]->(z:Z), (p)-[:p_y]->(y:Y)-[:y_w]->(w:W) "
                 "RETURN count(*);";
    expectSingleForkExtendChain(getEncodedPlan(query), false);

    auto prepared = conn->prepare(query);
    ASSERT_TRUE(prepared->isSuccess()) << prepared->getErrorMessage();
    for (auto i = 0; i < 2; ++i) {
        auto result = conn->execute(prepared.get());
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 24);
    }

    auto crossArmQuery = "MATCH (p:P {id: 1})-[r1:p_x]->(x:X)-[:x_z]->(z:Z), "
                         "(p)-[r2:p_y]->(y:Y)-[:y_w]->(w:W) "
                         "WHERE r1.w + r2.w >= 9 RETURN count(*);";
    expectSingleForkExtendChain(getEncodedPlan(crossArmQuery), true);
    auto preparedCrossArm = conn->prepare(crossArmQuery);
    ASSERT_TRUE(preparedCrossArm->isSuccess()) << preparedCrossArm->getErrorMessage();
    for (auto i = 0; i < 2; ++i) {
        auto result = conn->execute(preparedCrossArm.get());
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 3);
    }

    for (const auto* statement : {
             "UNWIND range(5, 3000) AS i CREATE (:X {id: i});",
             "MATCH (x:X {id: 4}), (z:Z) WHERE z.id <= 2 CREATE (x)-[:x_z]->(z);",
         }) {
        ASSERT_TRUE(conn->query(statement)->isSuccess()) << statement;
    }
    expectSingleForkExtendChain(getEncodedPlan("MATCH (p:P {id: 1})-[r:p_x]->(x:X)-[:x_z]->(z:Z), "
                                               "(p)-[:p_y]->(y:Y)-[:y_w]->(w:W) "
                                               "WHERE r.w % 2 = 0 RETURN count(*);"),
        true);
}

// match/fork_extend.test's *AfterMultiTableExtendRefill cases need the first extend's chunk
// refilled below the second extend. Ten P rows fail the filter, one of them with 200 edges: a plan
// that scans m first pays for those edges and the chain, which filters p first, does not. With
// one P row failing, the two plans tie.
TEST_F(OptimizerTest, MultiTableExtendOverMultiTableExtend) {
    for (const auto* statement : {
             "CREATE NODE TABLE P(id INT64 PRIMARY KEY);",
             "CREATE NODE TABLE X(id INT64 PRIMARY KEY);",
             "CREATE NODE TABLE Y(id INT64 PRIMARY KEY);",
             "CREATE NODE TABLE Z(id INT64 PRIMARY KEY);",
             "CREATE NODE TABLE W(id INT64 PRIMARY KEY);",
             "CREATE REL TABLE p_x(FROM P TO X, w INT64);",
             "CREATE REL TABLE p_y(FROM P TO Y, w INT64);",
             "CREATE REL TABLE x_z(FROM X TO Z);",
             "CREATE REL TABLE y_w(FROM Y TO W);",
             "CREATE REL TABLE a(FROM P TO X, w INT32);",
             "CREATE REL TABLE b(FROM P TO Y, w INT64);",
             "UNWIND range(-9, 2) AS i CREATE (:P {id: i});",
             "UNWIND range(1, 4) AS i CREATE (:X {id: i}), (:Z {id: i});",
             "UNWIND range(1, 200) AS i CREATE (:Y {id: i});",
             "MATCH (p:P {id: 0}), (y:Y) CREATE (p)-[:p_y {w: 1}]->(y), (p)-[:b {w: 1}]->(y);",
             "MATCH (p:P {id: 1}), (x:X {id: 1}) CREATE (p)-[:p_x {w: 2}]->(x), (p)-[:a {w: "
             "2}]->(x);",
             "MATCH (p:P {id: 2}), (x:X {id: 2}) CREATE (p)-[:p_x {w: 1}]->(x), (p)-[:a {w: "
             "1}]->(x);",
             "MATCH (p:P {id: 2}), (x:X {id: 3}) CREATE (p)-[:p_x {w: 2}]->(x), (p)-[:a {w: "
             "2}]->(x);",
             "MATCH (p:P {id: 2}), (x:X {id: 4}) CREATE (p)-[:p_x {w: 3}]->(x), (p)-[:a {w: "
             "3}]->(x);",
             "CREATE REL TABLE grp(FROM X TO Z, FROM Y TO W);",
             "MATCH (x:X), (z:Z) WHERE x.id = z.id CREATE (x)-[:grp]->(z);",
         }) {
        ASSERT_TRUE(conn->query(statement)->isSuccess()) << statement;
    }
    ASSERT_STREQ(getEncodedPlan("MATCH (p:P)-[r:p_x|:p_y]->(m)-[:grp]->(t) "
                                "WHERE p.id > 0 AND r.w % 2 = 0 RETURN count(*);")
                     .c_str(),
        "E(t)Filter()E(m)Filter()S(p)");
    ASSERT_STREQ(
        getEncodedPlan("MATCH (p:P)-[r:a|:b]->(m)-[:grp]->(t) WHERE p.id > 0 RETURN r.w, t.id;")
            .c_str(),
        "HJ(t._ID){S(t)}{E(t)E(m)Filter()S(p)}");
}

static planner::LogicalOperator* findOperator(planner::LogicalOperator* op,
    planner::LogicalOperatorType type) {
    std::vector<planner::LogicalOperator*> operators;
    collectOperators(op, type, operators);
    return operators.empty() ? nullptr : operators[0];
}

TEST_F(OptimizerTest, CrossProductExpressionKeyNotAddedToColumnKeyJoin) {
    auto plan = getRoot("MATCH (a:person), (b:person) WHERE b.gender = a.gender AND "
                        "b.ID = a.ID + 1 RETURN a.ID, b.ID");
    auto hashJoin =
        findOperator(plan->getLastOperator().get(), planner::LogicalOperatorType::HASH_JOIN);
    ASSERT_NE(hashJoin, nullptr);
    auto& conditions = hashJoin->constCast<planner::LogicalHashJoin>().getJoinConditions();
    ASSERT_EQ(conditions.size(), 1u);
    EXPECT_NE(conditions[0].first->toString().find("gender"), std::string::npos);
    EXPECT_NE(conditions[0].second->toString().find("gender"), std::string::npos);
    EXPECT_NE(findFilter(plan->getLastOperator().get()), nullptr);
}

TEST_F(OptimizerTest, CrossProductComputedKeysJoinTogether) {
    auto plan = getRoot("MATCH (a:person), (b:person) WHERE b.ID = a.ID + 1 AND "
                        "b.age = a.age - 5 RETURN a.ID, b.ID");
    auto hashJoin =
        findOperator(plan->getLastOperator().get(), planner::LogicalOperatorType::HASH_JOIN);
    ASSERT_NE(hashJoin, nullptr);
    EXPECT_EQ(hashJoin->constCast<planner::LogicalHashJoin>().getJoinConditions().size(), 2u);
}

static bool hasRowReducer(planner::LogicalOperator* op) {
    return findOperator(op, planner::LogicalOperatorType::AGGREGATE) != nullptr ||
           findOperator(op, planner::LogicalOperatorType::DISTINCT) != nullptr ||
           findOperator(op, planner::LogicalOperatorType::LIMIT) != nullptr;
}

TEST_F(OptimizerTest, LatePropertiesSkipAggregate) {
    auto plan =
        getRoot("MATCH (a:person)-[:knows]->(b:person) MATCH (b)-[:studyAt]->(o:organisation) "
                "WITH b, count(*) AS c RETURN b.fName, c");
    auto* root = plan->getLastOperator().get();
    auto* aggregate = findOperator(root, planner::LogicalOperatorType::AGGREGATE);
    ASSERT_NE(aggregate, nullptr);
    // b's scan has no properties left, so its join with the extend is removed.
    EXPECT_FALSE(scansNodeProperty(aggregate, "b", "fName"));
    EXPECT_FALSE(hasOperatorType(aggregate, planner::LogicalOperatorType::HASH_JOIN));
    auto* join = findOperator(root, planner::LogicalOperatorType::HASH_JOIN);
    ASSERT_NE(join, nullptr);
    EXPECT_TRUE(scansNodeProperty(join->getChild(0).get(), "b", "fName"));
    EXPECT_TRUE(hasRowReducer(join->getChild(1).get()));
    // The fetched rows' node IDs mask the scan. This does not pin the forced SIP direction: the
    // optimizer stores BUILD_TO_PROBE once it applies the mask, and tinysnb's build side is masked
    // without the force too.
    EXPECT_TRUE(
        hasOperatorType(join->getChild(1).get(), planner::LogicalOperatorType::SEMI_MASKER));
}

// The rewrite picks a lookup for b, then label pruning leaves b without a table (studyAt ends at
// organisation); the query has no rows and is planned with a join.
TEST_F(OptimizerTest, LatePropertiesOfPrunedNodeUseJoin) {
    auto plan = getRoot("MATCH (a:person)-[:studyAt]->(b:person) WITH b LIMIT 5 RETURN b.fName");
    EXPECT_FALSE(hasOperatorType(plan->getLastOperator().get(),
        planner::LogicalOperatorType::QUERY_PRIMARY_KEY_LOOKUP));
}

static std::vector<std::string> getFirstColumn(main::QueryResult& result) {
    std::vector<std::string> values;
    while (result.hasNext()) {
        values.push_back(result.getNext()->getValue(0)->toString());
    }
    return values;
}

// A prepared late fetch sees nodes created between two executions, through both the lookup and the
// join.
TEST_F(OptimizerTest, LatePropertiesAcrossInsert) {
    auto lookup =
        conn->prepare("MATCH (a:person) WITH a ORDER BY a.ID DESC LIMIT 1 RETURN a.fName");
    auto join = conn->prepare("MATCH (a:person) UNWIND [1] AS x WITH a, count(*) AS c "
                              "RETURN a.fName ORDER BY a.fName DESC LIMIT 1");
    ASSERT_TRUE(lookup->isSuccess() && join->isSuccess());
    EXPECT_EQ(getFirstColumn(*conn->execute(lookup.get())),
        std::vector<std::string>{"Hubert Blaine Wolfeschlegelsteinhausenbergerdorff"});
    EXPECT_EQ(getFirstColumn(*conn->execute(join.get())),
        std::vector<std::string>{"Hubert Blaine Wolfeschlegelsteinhausenbergerdorff"});
    ASSERT_TRUE(conn->query("CREATE (:person {ID: 100, fName: 'Zed'})")->isSuccess());
    EXPECT_EQ(getFirstColumn(*conn->execute(lookup.get())), std::vector<std::string>{"Zed"});
    EXPECT_EQ(getFirstColumn(*conn->execute(join.get())), std::vector<std::string>{"Zed"});
}

// A prepared late fetch is replanned after a column before the fetched one is dropped and the
// table is checkpointed, which renumbers its columns.
TEST_F(OptimizerTest, LatePropertiesAcrossDropColumnAndCheckpoint) {
    auto lookup = conn->prepare("MATCH (a:person) WITH a ORDER BY a.ID LIMIT 1 RETURN a.eyeSight");
    auto join = conn->prepare("MATCH (a:person) UNWIND [1] AS x WITH a, count(*) AS c "
                              "RETURN a.eyeSight ORDER BY a.eyeSight LIMIT 1");
    ASSERT_TRUE(lookup->isSuccess() && join->isSuccess());
    EXPECT_EQ(getFirstColumn(*conn->execute(lookup.get())), std::vector<std::string>{"5.000000"});
    EXPECT_EQ(getFirstColumn(*conn->execute(join.get())), std::vector<std::string>{"4.500000"});
    ASSERT_TRUE(conn->query("ALTER TABLE person DROP gender")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT")->isSuccess());
    EXPECT_EQ(getFirstColumn(*conn->execute(lookup.get())), std::vector<std::string>{"5.000000"});
    EXPECT_EQ(getFirstColumn(*conn->execute(join.get())), std::vector<std::string>{"4.500000"});
}

TEST_F(OptimizerTest, LatePropertiesAfterTopKUseLookup) {
    for (auto limit : {3, 1024}) {
        auto plan = getRoot(std::format(
            "MATCH (a:person) WITH a ORDER BY a.ID DESC LIMIT {} RETURN a.fName", limit));
        auto* lookup = findOperator(plan->getLastOperator().get(),
            planner::LogicalOperatorType::QUERY_PRIMARY_KEY_LOOKUP);
        ASSERT_NE(lookup, nullptr) << limit;
        EXPECT_TRUE(scansNodeProperty(lookup, "a", "fName"));
        EXPECT_TRUE(
            hasOperatorType(lookup->getChild(0).get(), planner::LogicalOperatorType::ORDER_BY));
        EXPECT_FALSE(scansNodeProperty(lookup->getChild(0).get(), "a", "fName"));
    }
}

// The lookups probe the index only after the statement's earlier writes to their table finished.
TEST_F(OptimizerTest, PrimaryKeyLookupAfterWriteAccumulates) {
    auto accumulatesBeforeLookup = [&](const std::string& query) {
        auto plan = getRoot(query);
        std::vector<planner::LogicalOperator*> lookups;
        collectOperators(plan->getLastOperator().get(),
            planner::LogicalOperatorType::QUERY_PRIMARY_KEY_LOOKUP, lookups);
        if (lookups.empty()) {
            ADD_FAILURE() << query;
            return false;
        }
        auto* op = lookups.front();
        while (op->getOperatorType() != planner::LogicalOperatorType::ACCUMULATE &&
               !planner::LogicalOperatorUtils::isUpdate(op->getOperatorType())) {
            if (op->getNumChildren() == 0) {
                return false;
            }
            op = op->getChild(0).get();
        }
        return op->getOperatorType() == planner::LogicalOperatorType::ACCUMULATE;
    };
    for (auto query : {"UNWIND [0] AS i CREATE (:person {ID: 100 + i}) WITH i "
                       "MATCH (b:person {ID: 100 + i}) RETURN b.ID",
             "UNWIND [0] AS i CREATE (:person {ID: 100 + i}) WITH i "
             "MATCH (a:person {ID: 100 + i}), (b:person {ID: 101 - i}) RETURN b.ID",
             "UNWIND [0] AS i MATCH (a:person {ID: i}) SET a.age = 1 WITH i "
             "MATCH (b:person {ID: i + 2}) RETURN b.age",
             "UNWIND [0] AS i MERGE (:person {ID: 100 + i}) WITH i "
             "MATCH (b:person {ID: 100 + i}) RETURN b.ID"}) {
        EXPECT_TRUE(accumulatesBeforeLookup(query)) << query;
    }
    EXPECT_FALSE(accumulatesBeforeLookup("UNWIND [0] AS i CREATE (:organisation {ID: 100 + i}) "
                                         "WITH i MATCH (b:person {ID: i}) RETURN b.ID"));
}

static uint64_t countLookups(planner::LogicalOperator* root) {
    std::vector<planner::LogicalOperator*> lookups;
    collectOperators(root, planner::LogicalOperatorType::QUERY_PRIMARY_KEY_LOOKUP, lookups);
    return lookups.size();
}

// A key reading two UNWIND groups keeps the join plan.
TEST_F(OptimizerTest, PrimaryKeyLookupKeyFromOneGroup) {
    auto plan = getRoot("UNWIND [0, 3] AS x UNWIND [2, 5] AS y MATCH (b:person {ID: x}) "
                        "RETURN b.ID");
    EXPECT_EQ(countLookups(plan->getLastOperator().get()), 1u);
    const std::string twoGroups = "UNWIND [0, 3] AS x UNWIND [2, 5] AS y "
                                  "MATCH (b:person {ID: x + y}) RETURN count(*)";
    plan = getRoot(twoGroups);
    EXPECT_EQ(countLookups(plan->getLastOperator().get()), 0u);
    EXPECT_EQ(getCount(*conn->query(twoGroups)), 4);
}

// The lookup operators of the plan, with the type of each one's only child.
static std::vector<planner::LogicalOperatorType> lookupChildTypes(planner::LogicalOperator* root) {
    std::vector<planner::LogicalOperator*> lookups;
    collectOperators(root, planner::LogicalOperatorType::QUERY_PRIMARY_KEY_LOOKUP, lookups);
    std::vector<planner::LogicalOperatorType> childTypes;
    for (auto* lookup : lookups) {
        childTypes.push_back(lookup->getChild(0)->getOperatorType());
    }
    return childTypes;
}

// A MATCH by a key read from one group of the input rows looks the keys of whole vectors up, so
// the group is not flattened below the lookup (issue #1749).
TEST_F(OptimizerTest, PrimaryKeyLookupKeyGroupStaysUnflat) {
    for (auto query : {"UNWIND range(1, 100000) AS target MATCH (u:person) WHERE u.ID = target "
                       "RETURN count(*)",
             "UNWIND range(1, 100000) AS target MATCH (u:person {ID: target}) RETURN u.fName",
             "UNWIND [1, 2, 3] AS target MATCH (u:person) WHERE u.ID = target + 1 RETURN u.ID",
             "UNWIND [{id: 1}, {id: 2}] AS row MATCH (u:person {ID: row.id}) RETURN u.fName",
             "UNWIND [0, 3] AS x UNWIND [2, 5] AS y MATCH (b:person {ID: y}) RETURN b.ID",
             "UNWIND [0, 3] AS x WITH x AS target MATCH (b:person) WHERE b.ID = target "
             "RETURN b.fName"}) {
        auto plan = getRoot(query);
        auto childTypes = lookupChildTypes(plan->getLastOperator().get());
        ASSERT_EQ(childTypes.size(), 1u) << query;
        EXPECT_NE(childTypes[0], planner::LogicalOperatorType::FLATTEN) << query;
    }
    // Nothing between the unwound keys and the aggregate needs a flat group.
    auto plan = getRoot("UNWIND range(1, 100000) AS target MATCH (u:person) WHERE u.ID = target "
                        "RETURN count(*)");
    EXPECT_FALSE(
        hasOperatorType(plan->getLastOperator().get(), planner::LogicalOperatorType::FLATTEN));
}

// A key that is volatile (nextval must run once per row) or reads two groups keeps the flattened
// input: the lookup reads one flat key at a time. Lambda and random() keys are not planned as
// lookups at all (their predicate is a plain filter), which is asserted so the test notices if
// that changes.
TEST_F(OptimizerTest, PrimaryKeyLookupKeepsFlatInputForUnbatchableKeys) {
    ASSERT_TRUE(conn->query("CREATE SEQUENCE pk_lookup_seq")->isSuccess());
    auto plan = getRoot("UNWIND range(0, 5) AS k MATCH (u:person) WHERE u.ID = "
                        "k + nextval('pk_lookup_seq') RETURN u.fName");
    auto childTypes = lookupChildTypes(plan->getLastOperator().get());
    ASSERT_EQ(childTypes.size(), 1u);
    EXPECT_EQ(childTypes[0], planner::LogicalOperatorType::FLATTEN);

    for (auto query : {"UNWIND range(0, 5) AS k MATCH (u:person) WHERE u.ID = "
                       "list_extract(list_transform([k], x -> x + 1), 1) RETURN u.fName",
             "UNWIND range(0, 5) AS k MATCH (u:person) WHERE u.ID = "
             "list_extract(list_transform([k], x -> x + 1), 1) + "
             "list_extract(list_transform([k], y -> y - 1), 1) RETURN u.fName",
             "UNWIND range(0, 5) AS k MATCH (u:person) WHERE u.ID = "
             "k + CAST(floor(random()) AS INT64) RETURN u.fName",
             "UNWIND [0, 3] AS x UNWIND [2, 5] AS y MATCH (b:person {ID: x + y}) RETURN b.ID"}) {
        EXPECT_EQ(countLookups(getRoot(query)->getLastOperator().get()), 0u) << query;
    }
}

// Only the lookups of a MATCH by key batch their keys. A late property fetch and a lookup join
// keep probing flat rows.
TEST_F(OptimizerTest, PrimaryKeyLookupLateFetchKeepsFlatInput) {
    for (auto query : {"MATCH (a:person) WITH a ORDER BY a.ID DESC LIMIT 3 RETURN a.fName",
             "MATCH (a:person) WITH a ORDER BY a.ID DESC LIMIT 1024 RETURN a.fName"}) {
        auto plan = getRoot(query);
        auto childTypes = lookupChildTypes(plan->getLastOperator().get());
        ASSERT_EQ(childTypes.size(), 1u) << query;
        EXPECT_EQ(childTypes[0], planner::LogicalOperatorType::FLATTEN) << query;
    }
}

TEST_F(OptimizerTest, PrimaryKeyLookupJoinKeepsFlatInput) {
    if (common::DEFAULT_EXTEND_DIRECTION != common::ExtendDirection::BOTH) {
        GTEST_SKIP();
    }
    // The tables of LookupJoinCountsFlatOuterRows' lkp_small query.
    for (auto query : {"CREATE NODE TABLE lkp_small(id INT64, PRIMARY KEY(id));",
             "CREATE NODE TABLE lkp_target(id INT64, name STRING, PRIMARY KEY(id));",
             "CREATE REL TABLE lkp_small_to(FROM lkp_small TO lkp_target);",
             "UNWIND range(0, 9) AS i CREATE (:lkp_small {id: i});",
             "UNWIND range(0, 4999) AS i CREATE (:lkp_target {id: i, name: CAST(i AS STRING)});",
             "MATCH (a:lkp_small), (t:lkp_target) WHERE t.id % 250 = a.id "
             "CREATE (a)-[:lkp_small_to]->(t);"}) {
        auto result = conn->query(query);
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    }
    auto plan = getRoot("MATCH (a:lkp_small)-[:lkp_small_to]->(t:lkp_target) RETURN t.name;");
    auto childTypes = lookupChildTypes(plan->getLastOperator().get());
    ASSERT_EQ(childTypes.size(), 1u);
    EXPECT_EQ(childTypes[0], planner::LogicalOperatorType::FLATTEN);
}

TEST_F(OptimizerTest, PrimaryKeyLookupPerDisconnectedNode) {
    for (auto query :
        {"UNWIND [{s: 0, d: 2}] AS r MATCH (a:person {ID: r.s}), (b:person {ID: r.d}) "
         "RETURN a.ID, b.ID",
            "UNWIND [{s: 0, d: 2}] AS r WITH r MATCH (a:person {ID: r.s}) "
            "MATCH (b:person {ID: r.d}) RETURN a.ID, b.ID",
            "UNWIND [0] AS i WITH i AS s, i + 2 AS d MATCH (a:person {ID: s}), (b:person {ID: d}) "
            "RETURN a.ID, b.ID",
            "UNWIND [{s: 0, d: 1}] AS r MATCH (a:person {ID: r.s}), (b:organisation {ID: r.d}) "
            "RETURN a.ID, b.ID"}) {
        auto plan = getRoot(query);
        auto* root = plan->getLastOperator().get();
        EXPECT_EQ(countLookups(root), 2u) << query;
        EXPECT_FALSE(hasOperatorType(root, planner::LogicalOperatorType::SCAN_NODE_TABLE)) << query;
    }
}

// Without a usable key from the input row for every node, the clause keeps the join plan.
TEST_F(OptimizerTest, PrimaryKeyLookupNeedsRowKeyForEveryNode) {
    for (auto query : {"UNWIND [0] AS i MATCH (a:person {ID: i}), (b:organisation) RETURN a.ID",
             "UNWIND [0] AS i MATCH (a:person {ID: i}), (b:person {ID: 2}) RETURN a.ID",
             "UNWIND [0] AS i MATCH (a:person {ID: i}), (b:person {ID: a.ID + 2}) RETURN b.ID",
             "UNWIND [0] AS i MATCH (a:person {ID: i}), (b:person)-[:knows]->(c:person) "
             "RETURN a.ID",
             "UNWIND [0] AS i MATCH (a:person {ID: i}), (b:person:organisation {ID: i}) "
             "RETURN a.ID",
             "UNWIND [0] AS x UNWIND [2] AS y MATCH (a:person {ID: x}), (b:person {ID: x + y}) "
             "RETURN b.ID"}) {
        auto plan = getRoot(query);
        auto* root = plan->getLastOperator().get();
        EXPECT_EQ(countLookups(root), 0u) << query;
        EXPECT_TRUE(hasOperatorType(root, planner::LogicalOperatorType::SCAN_NODE_TABLE)) << query;
    }
}

// A MERGE runs after the lookups of its input finished, with one accumulate where its own plan
// already accumulates the input.
TEST_F(OptimizerTest, PrimaryKeyLookupBeforeMergeAccumulatesOnce) {
    auto accumulates = [&](const std::string& query) {
        std::vector<planner::LogicalOperator*> ops;
        collectOperators(getRoot(query)->getLastOperator().get(),
            planner::LogicalOperatorType::ACCUMULATE, ops);
        return ops.size();
    };
    EXPECT_EQ(accumulates("UNWIND [0, 7] AS i MATCH (a:person {ID: i}) MERGE (:person {ID: 7}) "
                          "RETURN count(*)"),
        1u);
    EXPECT_EQ(accumulates("UNWIND [0] AS i MATCH (a:person {ID: i}) MERGE (:person {ID: i + 100}) "
                          "RETURN count(*)"),
        1u);
}

// Issue #1699: chained correlated OPTIONAL MATCHes under LIMIT must push the cap through
// LEFT joins into each correlated ACCUMULATE so intermediate ResultCollectors stop at LIMIT rows
// instead of materializing ~1.3B rows and exhausting a 12 GiB buffer pool.
TEST_F(OptimizerTest, Issue1699ChainedOptionalMatchLimitPushDown) {
    // 512 MiB is 24x smaller than the 12 GiB buffer pool that OOM'd in issue #1699.
    main::SystemConfig cfg(512 * 1024 * 1024 /* 512 MiB buffer pool */);
    auto memDb = std::make_unique<main::Database>("", cfg);
    auto memConn = std::make_unique<main::Connection>(memDb.get());
    ASSERT_TRUE(memConn
                    ->query("CREATE NODE TABLE Person(id INT64, age INT64, name STRING, "
                            "score DOUBLE, PRIMARY KEY(id));")
                    ->isSuccess());
    ASSERT_TRUE(
        memConn->query("CREATE REL TABLE KNOWS(FROM Person TO Person, since INT64);")->isSuccess());
    ASSERT_TRUE(memConn
                    ->query("UNWIND range(1, 23) AS i CREATE (:Person {id: i, age: 42, "
                            "name: '\\\\*', score: -999.99});")
                    ->isSuccess());
    ASSERT_TRUE(memConn
                    ->query("UNWIND range(1, 48) AS k MATCH (a:Person), (b:Person) "
                            "CREATE (a)-[:KNOWS {since: 42}]->(b);")
                    ->isSuccess());

    const std::string query =
        "MATCH p1 = (n1:Person)-[r1:KNOWS]->(n2:Person)-[r2:KNOWS]->(n3:Person) "
        "WHERE size(relationships(p1)) <= 4 AND n1.id = 2 "
        "OPTIONAL MATCH (n3)-[:KNOWS]->(a:Person) "
        "OPTIONAL MATCH (n3)-[:KNOWS]->(b:Person) "
        "RETURN p1, relationships(p1) AS v1 LIMIT 46";

    // Plan check: every LEFT join's probe-side ACCUMULATE must be capped by a pushed LIMIT.
    auto plan = TestRunner::getLogicalPlan(query, *memConn);
    std::vector<planner::LogicalOperator*> joins;
    collectOperators(plan->getLastOperator().get(), planner::LogicalOperatorType::HASH_JOIN, joins);
    size_t leftAccJoinsChecked = 0;
    for (auto* op : joins) {
        const auto& join = op->constCast<planner::LogicalHashJoin>();
        if (join.getJoinType() != common::JoinType::LEFT) {
            continue;
        }
        auto* probe = join.getChild(0).get();
        while (probe->getOperatorType() == planner::LogicalOperatorType::FLATTEN) {
            probe = probe->getChild(0).get();
        }
        ASSERT_EQ(probe->getOperatorType(), planner::LogicalOperatorType::ACCUMULATE);
        auto* accChild = probe->getChild(0).get();
        while (accChild->getOperatorType() == planner::LogicalOperatorType::FLATTEN) {
            accChild = accChild->getChild(0).get();
        }
        EXPECT_EQ(accChild->getOperatorType(), planner::LogicalOperatorType::LIMIT)
            << "Expected pushed LIMIT under LEFT-join ACCUMULATE:\n"
            << plan->getLastOperator()->toString();
        ++leftAccJoinsChecked;
    }
    ASSERT_EQ(leftAccJoinsChecked, 2u);

    // Execution check: must finish inside the 512 MiB pool and return all 46 rows.
    auto result = memConn->query(query);
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    EXPECT_EQ(result->getNumTuples(), 46u);
}

TEST_F(OptimizerTest, LimitPushDownAcrossOptionalMatchWithSkipAndLimit) {
    // SKIP 2 LIMIT 3 over OPTIONAL MATCH must push cap (2 + 3 = 5) into the probe ACCUMULATE
    // while keeping SKIP 2 LIMIT 3 on top so the result matches the unoptimized query.
    const std::string query = "MATCH (a:person) OPTIONAL MATCH (a)-[:knows]->(b:person) "
                              "RETURN a.ID, b.ID SKIP 2 LIMIT 3";
    auto plan = getRoot(query);
    std::vector<planner::LogicalOperator*> accumulates;
    collectOperators(plan->getLastOperator().get(), planner::LogicalOperatorType::ACCUMULATE,
        accumulates);
    ASSERT_FALSE(accumulates.empty());
    for (auto* acc : accumulates) {
        auto* child = acc->getChild(0).get();
        while (child->getOperatorType() == planner::LogicalOperatorType::FLATTEN) {
            child = child->getChild(0).get();
        }
        EXPECT_EQ(child->getOperatorType(), planner::LogicalOperatorType::LIMIT);
    }
    auto result = conn->query(query);
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    EXPECT_EQ(result->getNumTuples(), 3u);
}

TEST_F(OptimizerTest, LimitPushDownThroughOptionalMatchPreservesOrderByTopK) {
    // ORDER BY before OPTIONAL MATCH + outer LIMIT must preserve exact sorted order and tighten
    // the inner TOP_K limit from 4 down to the outer LIMIT (3), capping the ACCUMULATE at 3 rows.
    const std::string query = "MATCH (a:person) WITH a ORDER BY a.ID ASC LIMIT 4 "
                              "OPTIONAL MATCH (a)-[:knows]->(b:person) "
                              "RETURN a.ID, b.ID LIMIT 3";
    auto result = conn->query(query);
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    EXPECT_EQ(result->getNumTuples(), 3u);
    auto plan = getRoot(query);
    auto* orderBy =
        findOperator(plan->getLastOperator().get(), planner::LogicalOperatorType::ORDER_BY);
    ASSERT_NE(orderBy, nullptr);
    auto& orderByOp = orderBy->constCast<planner::LogicalOrderBy>();
    ASSERT_TRUE(orderByOp.hasLimitNum());
    EXPECT_EQ(binder::ExpressionUtil::evaluateAsSkipLimit(*orderByOp.getLimitNum()), 3u);

    // Inner ORDER BY SKIP 1 LIMIT 2 followed by outer LIMIT 3 must NOT widen the inner LIMIT 2.
    const std::string skipQuery = "MATCH (a:person) WITH a ORDER BY a.ID ASC SKIP 1 LIMIT 2 "
                                  "OPTIONAL MATCH (a)-[:studyAt]->(o:organisation) "
                                  "RETURN a.ID, o.ID LIMIT 3";
    auto skipPlan = getRoot(skipQuery);
    auto* skipOrderBy =
        findOperator(skipPlan->getLastOperator().get(), planner::LogicalOperatorType::ORDER_BY);
    ASSERT_NE(skipOrderBy, nullptr);
    auto& skipOrderByOp = skipOrderBy->constCast<planner::LogicalOrderBy>();
    ASSERT_TRUE(skipOrderByOp.hasSkipNum());
    ASSERT_TRUE(skipOrderByOp.hasLimitNum());
    EXPECT_EQ(binder::ExpressionUtil::evaluateAsSkipLimit(*skipOrderByOp.getSkipNum()), 1u);
    EXPECT_EQ(binder::ExpressionUtil::evaluateAsSkipLimit(*skipOrderByOp.getLimitNum()), 2u);
    auto skipRes = conn->query(skipQuery);
    ASSERT_TRUE(skipRes->isSuccess()) << skipRes->getErrorMessage();
    EXPECT_EQ(skipRes->getNumTuples(), 2u);

    // Outer LIMIT tighter than an inner WITH ... LIMIT must also cap the intermediate ACCUMULATE
    // at the tighter outer bound (5), not leave it uncapped at 20000.
    const std::string innerLargerLimit = "MATCH (a:person) WITH a LIMIT 20000 "
                                         "OPTIONAL MATCH (a)-[:knows]->(b:person) "
                                         "RETURN a.ID, b.ID LIMIT 5";
    auto innerPlan = getRoot(innerLargerLimit);
    auto* innerAcc =
        findOperator(innerPlan->getLastOperator().get(), planner::LogicalOperatorType::ACCUMULATE);
    ASSERT_NE(innerAcc, nullptr);
    auto* innerAccChild = innerAcc->getChild(0).get();
    while (innerAccChild->getOperatorType() == planner::LogicalOperatorType::FLATTEN) {
        innerAccChild = innerAccChild->getChild(0).get();
    }
    ASSERT_EQ(innerAccChild->getOperatorType(), planner::LogicalOperatorType::LIMIT);
    auto& innerAccLimit = innerAccChild->constCast<planner::LogicalLimit>();
    ASSERT_TRUE(innerAccLimit.hasLimitNum());
    EXPECT_EQ(binder::ExpressionUtil::evaluateAsSkipLimit(*innerAccLimit.getLimitNum()), 5u);
    auto innerRes = conn->query(innerLargerLimit);
    ASSERT_TRUE(innerRes->isSuccess()) << innerRes->getErrorMessage();
    EXPECT_EQ(innerRes->getNumTuples(), 5u);
}

TEST_F(OptimizerTest, LimitPushDownIntoCrossProductAndOptionalLimitZero) {
    // Regular cross product: build side capped at LIMIT 4.
    const std::string cpQuery = "MATCH (a:person), (b:person) RETURN a.ID, b.ID LIMIT 4";
    auto cpPlan = getRoot(cpQuery);
    auto* cpOp =
        findOperator(cpPlan->getLastOperator().get(), planner::LogicalOperatorType::CROSS_PRODUCT);
    ASSERT_NE(cpOp, nullptr);
    EXPECT_TRUE(hasOperatorType(cpOp->getChild(1).get(), planner::LogicalOperatorType::LIMIT));
    auto cpRes = conn->query(cpQuery);
    ASSERT_TRUE(cpRes->isSuccess()) << cpRes->getErrorMessage();
    EXPECT_EQ(cpRes->getNumTuples(), 4u);

    // LIMIT 0 on OPTIONAL MATCH must return 0 rows and must NOT push LIMIT 0 into the
    // CROSS_PRODUCT(OPTIONAL_) build side (which would synthesize a NULL row on 0 build tuples).
    const std::string optZero =
        "MATCH (a:person) OPTIONAL MATCH (b:organisation) RETURN a.ID, b.ID LIMIT 0";
    auto optZeroPlan = getRoot(optZero);
    auto* optCp = findOperator(optZeroPlan->getLastOperator().get(),
        planner::LogicalOperatorType::CROSS_PRODUCT);
    ASSERT_NE(optCp, nullptr);
    EXPECT_FALSE(hasOperatorType(optCp->getChild(1).get(), planner::LogicalOperatorType::LIMIT))
        << optZeroPlan->getLastOperator()->toString();
    auto optZeroRes = conn->query(optZero);
    ASSERT_TRUE(optZeroRes->isSuccess()) << optZeroRes->getErrorMessage();
    EXPECT_EQ(optZeroRes->getNumTuples(), 0u);
}

TEST_F(OptimizerTest, LimitPushDownRespectsWriteBarrier) {
    // Every matched person must execute CREATE even when followed by OPTIONAL MATCH + LIMIT 2.
    auto beforeCount = getCount(*conn->query("MATCH (o:organisation) RETURN count(o)"));
    auto personCount = getCount(*conn->query("MATCH (p:person) RETURN count(p)"));
    const std::string writeQuery =
        "MATCH (p:person) CREATE (:organisation {ID: 10000 + p.ID}) "
        "WITH p OPTIONAL MATCH (p)-[:knows]->(f:person) RETURN p.ID, f.ID LIMIT 2";
    auto res = conn->query(writeQuery);
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    EXPECT_EQ(res->getNumTuples(), 2u);
    auto afterCount = getCount(*conn->query("MATCH (o:organisation) RETURN count(o)"));
    EXPECT_EQ(afterCount, beforeCount + personCount);
}

TEST_F(OptimizerTest, DistinctNotDroppedThroughPrimaryKeyLookup) {
    // QUERY_PRIMARY_KEY_LOOKUP can map distinct input rows (p.id = 1, 2) onto the same looked-up
    // target node (q.id = 3 via p.f = 3), so RemoveUnnecessaryDistinctOptimizer must NOT drop
    // DISTINCT on q or q.id.
    auto memDb = std::make_unique<main::Database>("", main::SystemConfig());
    auto memConn = std::make_unique<main::Connection>(memDb.get());
    ASSERT_TRUE(
        memConn->query("CREATE NODE TABLE P(id INT64, f INT64, PRIMARY KEY(id));")->isSuccess());
    ASSERT_TRUE(memConn->query("CREATE (:P {id: 1, f: 3}), (:P {id: 2, f: 3}), (:P {id: 3, f: 1});")
                    ->isSuccess());

    const std::string returnDistinct =
        "MATCH (p:P) WITH p MATCH (q:P {id: p.f}) RETURN DISTINCT q.id ORDER BY q.id";
    auto plan1 = TestRunner::getLogicalPlan(returnDistinct, *memConn);
    EXPECT_TRUE(
        hasOperatorType(plan1->getLastOperator().get(), planner::LogicalOperatorType::DISTINCT));
    auto res1 = memConn->query(returnDistinct);
    ASSERT_TRUE(res1->isSuccess()) << res1->getErrorMessage();
    ASSERT_EQ(res1->getNumTuples(), 2u);
    EXPECT_EQ(res1->getNext()->getValue(0)->getValue<int64_t>(), 1);
    EXPECT_EQ(res1->getNext()->getValue(0)->getValue<int64_t>(), 3);

    const std::string withDistinct =
        "MATCH (p:P) WITH p MATCH (q:P {id: p.f}) WITH DISTINCT q RETURN q.id ORDER BY q.id";
    auto plan2 = TestRunner::getLogicalPlan(withDistinct, *memConn);
    EXPECT_TRUE(
        hasOperatorType(plan2->getLastOperator().get(), planner::LogicalOperatorType::DISTINCT));
    auto res2 = memConn->query(withDistinct);
    ASSERT_TRUE(res2->isSuccess()) << res2->getErrorMessage();
    ASSERT_EQ(res2->getNumTuples(), 2u);
    EXPECT_EQ(res2->getNext()->getValue(0)->getValue<int64_t>(), 1);
    EXPECT_EQ(res2->getNext()->getValue(0)->getValue<int64_t>(), 3);
}

TEST_F(OptimizerTest, RecursiveExtendLimitPushDownRespectsSemiMask) {
    // Filtered start-node recursive extend + LIMIT:
    // - With semi-mask enabled (default), the build-side SEMI_MASKER restricts RECURSIVE_EXTEND
    //   to matching start nodes, so every emitted path survives the INNER join and LIMIT 5 is
    //   safely pushed into RECURSIVE_EXTEND.
    // - With semi-mask disabled, RECURSIVE_EXTEND enumerates unfiltered nodes first, so LIMIT 5
    //   must NOT be pushed into RECURSIVE_EXTEND (otherwise rows matching a.id = 50 are missed).
    auto memDb = std::make_unique<main::Database>("", main::SystemConfig());
    auto memConn = std::make_unique<main::Connection>(memDb.get());
    ASSERT_TRUE(
        memConn->query("CREATE NODE TABLE P(id INT64, grp INT64, PRIMARY KEY(id));")->isSuccess());
    ASSERT_TRUE(memConn->query("CREATE REL TABLE K(FROM P TO P);")->isSuccess());
    ASSERT_TRUE(
        memConn->query("UNWIND range(1, 50) AS i CREATE (:P {id: i, grp: i % 2});")->isSuccess());
    ASSERT_TRUE(memConn->query("MATCH (a:P), (b:P) WHERE b.id = a.id + 1 CREATE (a)-[:K]->(b);")
                    ->isSuccess());
    ASSERT_TRUE(
        memConn
            ->query(
                "MATCH (a:P {id: 1}), (b:P) WHERE b.id >= 2 AND b.id <= 6 CREATE (a)-[:K]->(b);")
            ->isSuccess());
    ASSERT_TRUE(
        memConn
            ->query(
                "MATCH (a:P {id: 50}), (b:P) WHERE b.id >= 1 AND b.id <= 5 CREATE (a)-[:K]->(b);")
            ->isSuccess());

    for (const std::string& q :
        {
            std::string("MATCH p = (a:P)-[:K*1..3]->(b:P) WHERE a.id = 1 RETURN length(p) LIMIT 5"),
            std::string(
                "MATCH p = (a:P)-[:K*1..3]->(b:P) WHERE a.grp = 1 RETURN length(p) LIMIT 5"),
        }) {
        auto plan = TestRunner::getLogicalPlan(q, *memConn);
        auto* rec = findOperator(plan->getLastOperator().get(),
            planner::LogicalOperatorType::RECURSIVE_EXTEND);
        ASSERT_NE(rec, nullptr) << plan->getLastOperator()->toString();
        EXPECT_EQ(rec->constCast<planner::LogicalRecursiveExtend>().getLimitNum(), 5u)
            << plan->getLastOperator()->toString();
        auto res = memConn->query(q);
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
        EXPECT_EQ(res->getNumTuples(), 5u);
    }

    ASSERT_TRUE(memConn->query("CALL enable_semi_mask=false;")->isSuccess());
    const std::string unmaskedQuery =
        "MATCH p = (a:P)-[:K*1..3]->(b:P) WHERE a.id = 50 RETURN length(p) LIMIT 5";
    auto unmaskedPlan = TestRunner::getLogicalPlan(unmaskedQuery, *memConn);
    auto* unmaskedRec = findOperator(unmaskedPlan->getLastOperator().get(),
        planner::LogicalOperatorType::RECURSIVE_EXTEND);
    ASSERT_NE(unmaskedRec, nullptr);
    EXPECT_EQ(unmaskedRec->constCast<planner::LogicalRecursiveExtend>().getLimitNum(),
        common::INVALID_LIMIT)
        << unmaskedPlan->getLastOperator()->toString();
    auto unmaskedRes = memConn->query(unmaskedQuery);
    ASSERT_TRUE(unmaskedRes->isSuccess()) << unmaskedRes->getErrorMessage();
    EXPECT_EQ(unmaskedRes->getNumTuples(), 5u);
}

TEST_F(OptimizerTest, BoundExpandSkippedAfterOptionalCrossProduct) {
    // Unmarked OPTIONAL MATCH cross-product can supply NULL for b, so a subsequent MATCH
    // (b)-[:K]->(c) must not expand NULL nodes and must return 0 rows.
    auto memDb = std::make_unique<main::Database>("", main::SystemConfig());
    auto memConn = std::make_unique<main::Connection>(memDb.get());
    ASSERT_TRUE(memConn->query("CREATE NODE TABLE P(id INT64 PRIMARY KEY);")->isSuccess());
    ASSERT_TRUE(memConn->query("CREATE REL TABLE K(FROM P TO P);")->isSuccess());
    ASSERT_TRUE(memConn->query("CREATE (:P {id: 1})-[:K]->(:P {id: 2});")->isSuccess());

    auto res = memConn->query("MATCH (a:P) OPTIONAL MATCH (b:P) WHERE b.id > 100 "
                              "MATCH (b)-[:K]->(c:P) RETURN a.id, b.id, c.id");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    EXPECT_EQ(res->getNumTuples(), 0u);
}

TEST_F(OptimizerTest, OneToOneInnerJoinLimitPushDownAndNullableProbeGuard) {
    // 1) Non-null 1:1 INNER join (unfiltered unique node table on build side) pushes LIMIT onto
    //    probe (capping RECURSIVE_EXTEND directly).
    const std::string oneToOneQuery =
        "MATCH (a:person)-[:knows*1..2]->(b:person) RETURN a.ID, b.ID LIMIT 3";
    auto oneToOnePlan = getRoot(oneToOneQuery);
    auto* rec = findOperator(oneToOnePlan->getLastOperator().get(),
        planner::LogicalOperatorType::RECURSIVE_EXTEND);
    ASSERT_NE(rec, nullptr);
    EXPECT_EQ(rec->constCast<planner::LogicalRecursiveExtend>().getLimitNum(), 3u);
    auto oneToOneRes = conn->query(oneToOneQuery);
    ASSERT_TRUE(oneToOneRes->isSuccess()) << oneToOneRes->getErrorMessage();
    EXPECT_EQ(oneToOneRes->getNumTuples(), 3u);

    // 2) Nullable probe key (from OPTIONAL MATCH): INNER join with a unique node table must NOT
    //    push LIMIT onto the probe side, because NULL probe keys are dropped by the INNER join.
    auto memDb = std::make_unique<main::Database>("", main::SystemConfig());
    auto memConn = std::make_unique<main::Connection>(memDb.get());
    ASSERT_TRUE(memConn->query("CREATE NODE TABLE P(id INT64 PRIMARY KEY);")->isSuccess());
    ASSERT_TRUE(memConn->query("CREATE REL TABLE K(FROM P TO P);")->isSuccess());
    ASSERT_TRUE(memConn->query("UNWIND range(1, 10) AS i CREATE (:P {id: i});")->isSuccess());
    ASSERT_TRUE(
        memConn->query("MATCH (a:P {id: 10}), (b:P {id: 1}) CREATE (a)-[:K]->(b);")->isSuccess());
    const std::string nullableProbeQuery =
        "MATCH (a:P) OPTIONAL MATCH (a)-[:K]->(b:P) "
        "WITH a, b MATCH (c:P) WHERE c.id = b.id RETURN a.id, c.id LIMIT 1";
    auto nullableRes = memConn->query(nullableProbeQuery);
    ASSERT_TRUE(nullableRes->isSuccess()) << nullableRes->getErrorMessage();
    ASSERT_EQ(nullableRes->getNumTuples(), 1u);
    auto tuple = nullableRes->getNext();
    EXPECT_EQ(tuple->getValue(0)->getValue<int64_t>(), 10);
    EXPECT_EQ(tuple->getValue(1)->getValue<int64_t>(), 1);
}

TEST_F(OptimizerTest, StripOrderByThroughChainedLimitBeforeCountStar) {
    // RemoveUnnecessaryOrderByOptimizer::stripOrderByBelow walks through COMBINE_LIMIT (LIMIT 3)
    // to strip the ORDER_BY beneath it while preserving row-count semantics.
    const std::string query =
        "MATCH (n:person) WITH n ORDER BY n.ID DESC LIMIT 5 WITH n LIMIT 3 RETURN count(*)";
    auto plan = getRoot(query);
    EXPECT_FALSE(
        hasOperatorType(plan->getLastOperator().get(), planner::LogicalOperatorType::ORDER_BY))
        << plan->getLastOperator()->toString();
    auto res = conn->query(query);
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    ASSERT_EQ(res->getNumTuples(), 1u);
    EXPECT_EQ(res->getNext()->getValue(0)->getValue<int64_t>(), 3);
}

TEST_F(OptimizerTest, FilterPushDownThroughOptionalMatchProbeToPrimaryKeyScan) {
    const std::string query = "MATCH (a:person) OPTIONAL MATCH (a)-[:knows]->(b:person) "
                              "WITH a, b WHERE a.ID = 0 RETURN a.ID, b.ID ORDER BY b.ID";
    const std::string expectedQuery = "MATCH (a:person) WHERE a.ID = 0 "
                                      "OPTIONAL MATCH (a)-[:knows]->(b:person) "
                                      "RETURN a.ID, b.ID ORDER BY b.ID";
    auto plan = getRoot(query);
    std::vector<planner::LogicalOperator*> scans;
    collectOperators(plan->getLastOperator().get(), planner::LogicalOperatorType::SCAN_NODE_TABLE,
        scans);
    bool foundPKScan = false;
    for (auto* op : scans) {
        if (op->constCast<planner::LogicalScanNodeTable>().getScanType() ==
            planner::LogicalScanNodeTableType::PRIMARY_KEY_SCAN) {
            foundPKScan = true;
            break;
        }
    }
    EXPECT_TRUE(foundPKScan) << "Expected a.ID = 0 to push through LEFT join + ACCUMULATE:\n"
                             << plan->getLastOperator()->toString();
    auto res = conn->query(query);
    auto exp = conn->query(expectedQuery);
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    ASSERT_TRUE(exp->isSuccess()) << exp->getErrorMessage();
    EXPECT_EQ(TestHelper::convertResultToString(*res), TestHelper::convertResultToString(*exp));
}

TEST_F(OptimizerTest, FilterPushDownDoesNotPushBuildPredicateIntoOptionalMatch) {
    // Regression guard for the new pass-through/split paths: build-only filters above OPTIONAL
    // MATCH (LEFT join or OPTIONAL CROSS_PRODUCT) must stay above the join so they return 0 rows
    // rather than synthesizing NULL-padded rows.
    const std::string leftQuery = "MATCH (a:person) OPTIONAL MATCH (a)-[:knows]->(b:person) "
                                  "WITH a, b WHERE b.ID = 9999 RETURN a.ID, b.ID";
    auto leftRes = conn->query(leftQuery);
    ASSERT_TRUE(leftRes->isSuccess()) << leftRes->getErrorMessage();
    EXPECT_EQ(leftRes->getNumTuples(), 0u);

    const std::string cpQuery = "MATCH (a:person) OPTIONAL MATCH (b:organisation) "
                                "WITH a, b WHERE b.ID = 9999 RETURN a.ID, b.ID";
    auto cpRes = conn->query(cpQuery);
    ASSERT_TRUE(cpRes->isSuccess()) << cpRes->getErrorMessage();
    EXPECT_EQ(cpRes->getNumTuples(), 0u);
}

TEST_F(OptimizerTest, FilterPushDownThroughExtendAndDistinctToPrimaryKeyScan) {
    for (const auto* query :
        {"MATCH (a:person)-[:knows]->(b:person) WITH a, b WHERE a.ID = 0 RETURN a.ID, b.ID",
            "MATCH (a:person) WITH DISTINCT a.ID AS id WHERE id = 0 RETURN id"}) {
        auto plan = getRoot(query);
        std::vector<planner::LogicalOperator*> scans;
        collectOperators(plan->getLastOperator().get(),
            planner::LogicalOperatorType::SCAN_NODE_TABLE, scans);
        bool foundPKScan = false;
        for (auto* op : scans) {
            if (op->constCast<planner::LogicalScanNodeTable>().getScanType() ==
                planner::LogicalScanNodeTableType::PRIMARY_KEY_SCAN) {
                foundPKScan = true;
                break;
            }
        }
        EXPECT_TRUE(foundPKScan) << query << "\n" << plan->getLastOperator()->toString();
        auto res = conn->query(query);
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
        EXPECT_GT(res->getNumTuples(), 0u) << query;
    }
}

TEST_F(OptimizerTest, FilterPushDownPreservesWithGuardBeforeFalliblePredicate) {
    // Regression guard for the new PROJECTION pass-through: tinysnb has a person with age = 35,
    // so dividing by (a.age - 35) must not push ahead of the inner WHERE a.age > 35 guard.
    const std::string query =
        "MATCH (a:person) WHERE a.age > 35 WITH a WHERE 100 / (a.age - 35) > 0 RETURN a.ID";
    auto res = conn->query(query);
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    EXPECT_GT(res->getNumTuples(), 0u);
}

TEST_F(OptimizerTest, FilterPushDownGroupKeyFunctionCastAndInPredicates) {
    // Group-key predicates using IN, widening casts (INT64 -> DOUBLE), or computed arithmetic
    // expressions must still move below AGGREGATE so the aggregate does not materialize full
    // cross-product groups.
    main::SystemConfig cfg(64 * 1024 * 1024 /* 64 MiB buffer pool */);
    auto memDb = std::make_unique<main::Database>("", cfg);
    auto memConn = std::make_unique<main::Connection>(memDb.get());
    ASSERT_TRUE(
        memConn->query("CREATE NODE TABLE Person(id INT64, PRIMARY KEY(id));")->isSuccess());
    ASSERT_TRUE(memConn->query("UNWIND range(1, 500) AS i CREATE (:Person {id: i});")->isSuccess());

    // 1) IN over literals pushes all the way below AGGREGATE into the p1 scan branch, where it
    // becomes a primary-key lookup.
    {
        const std::string q = "MATCH (p0:Person) WITH p0.id AS entity_id, COUNT(p0.id) AS m0 "
                              "MATCH (p1:Person) WITH entity_id, m0, p1.id AS e1, AVG(p1.id) AS m1 "
                              "WHERE e1 IN [1, 2, 3] RETURN COUNT(*)";
        auto plan = TestRunner::getLogicalPlan(q, *memConn);
        auto* agg =
            findOperator(plan->getLastOperator().get(), planner::LogicalOperatorType::AGGREGATE);
        ASSERT_NE(agg, nullptr);
        std::vector<planner::LogicalOperator*> scans;
        collectOperators(agg->getChild(0).get(), planner::LogicalOperatorType::SCAN_NODE_TABLE,
            scans);
        EXPECT_TRUE(std::any_of(scans.begin(), scans.end(), [](planner::LogicalOperator* op) {
            return op->constCast<planner::LogicalScanNodeTable>().getScanType() ==
                   planner::LogicalScanNodeTableType::PRIMARY_KEY_SCAN;
        })) << plan->getLastOperator()->toString();
        auto res = memConn->query(q);
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
        EXPECT_EQ(res->getNext()->getValue(0)->getValue<int64_t>(), 1500);
    }

    // 2) Implicit widening cast (e1 < 5.5 -> CAST_TO_DOUBLE(e1) < 5.5) pushes below AGGREGATE.
    {
        const std::string q = "MATCH (p0:Person) WITH p0.id AS entity_id, COUNT(p0.id) AS m0 "
                              "MATCH (p1:Person) WITH entity_id, m0, p1.id AS e1, AVG(p1.id) AS m1 "
                              "WHERE e1 < 5.5 RETURN COUNT(*)";
        auto plan = TestRunner::getLogicalPlan(q, *memConn);
        auto* agg =
            findOperator(plan->getLastOperator().get(), planner::LogicalOperatorType::AGGREGATE);
        ASSERT_NE(agg, nullptr);
        EXPECT_TRUE(hasOperatorType(agg->getChild(0).get(), planner::LogicalOperatorType::FILTER))
            << plan->getLastOperator()->toString();
        auto res = memConn->query(q);
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
        EXPECT_EQ(res->getNext()->getValue(0)->getValue<int64_t>(), 2500);
    }

    // 3) Potentially-throwing group-key equality (`e1 = entity_id + 0`) moves directly under
    //    AGGREGATE and converts the underlying CROSS_PRODUCT into a computed-key HASH_JOIN.
    {
        const std::string q = "MATCH (p0:Person) WITH p0.id AS entity_id, COUNT(p0.id) AS m0 "
                              "MATCH (p1:Person) WITH entity_id, m0, p1.id AS e1, AVG(p1.id) AS m1 "
                              "WHERE e1 = entity_id + 0 RETURN COUNT(*)";
        auto plan = TestRunner::getLogicalPlan(q, *memConn);
        auto* agg =
            findOperator(plan->getLastOperator().get(), planner::LogicalOperatorType::AGGREGATE);
        ASSERT_NE(agg, nullptr);
        EXPECT_TRUE(
            hasOperatorType(agg->getChild(0).get(), planner::LogicalOperatorType::HASH_JOIN))
            << plan->getLastOperator()->toString();
        auto res = memConn->query(q);
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
        EXPECT_EQ(res->getNext()->getValue(0)->getValue<int64_t>(), 500);
    }

    // 4) Potentially-throwing group-key filter after an inner guard stays above the inner guard
    //    (below AGGREGATE), never throwing divide-by-zero.
    {
        const std::string q = "MATCH (a:person) WHERE a.age > 35 "
                              "WITH a.age AS age, count(*) AS c "
                              "WHERE 100 / (age - 35) > 0 RETURN age, c";
        auto res = conn->query(q);
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
        EXPECT_GT(res->getNumTuples(), 0u);
    }
}

TEST_F(OptimizerTest, FilterPushDownRandomVsStatefulVolatileBarriers) {
    auto memDb = std::make_unique<main::Database>("", main::SystemConfig());
    auto memConn = std::make_unique<main::Connection>(memDb.get());
    ASSERT_TRUE(
        memConn->query("CREATE NODE TABLE K(id INT64, v INT64, PRIMARY KEY(id));")->isSuccess());
    ASSERT_TRUE(
        memConn->query("UNWIND range(1, 500) AS i CREATE (:K {id: i, v: i});")->isSuccess());

    // Stateless random() must NOT hold back a join equality written after it: `n.v = m.v` still
    // converts the CROSS_PRODUCT into a HASH_JOIN with the random() FILTER above the join.
    {
        const std::string q =
            "MATCH (n:K), (m:K) WHERE random() < 2.0 AND n.v = m.v RETURN count(*)";
        auto plan = TestRunner::getLogicalPlan(q, *memConn);
        EXPECT_TRUE(
            hasOperatorType(plan->getLastOperator().get(), planner::LogicalOperatorType::HASH_JOIN))
            << plan->getLastOperator()->toString();
        EXPECT_FALSE(hasOperatorType(plan->getLastOperator().get(),
            planner::LogicalOperatorType::CROSS_PRODUCT))
            << plan->getLastOperator()->toString();
        auto res = memConn->query(q);
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
        EXPECT_EQ(res->getNext()->getValue(0)->getValue<int64_t>(), 500);
    }

    // Filters must NOT push through a PROJECTION or DISTINCT that computes nextval('s'), which
    // would reduce how many times nextval() executes and alter currval('s').
    ASSERT_TRUE(memConn->query("CREATE NODE TABLE T(id INT64, PRIMARY KEY(id));")->isSuccess());
    ASSERT_TRUE(memConn->query("UNWIND range(1, 10000) AS i CREATE (:T {id: i});")->isSuccess());
    ASSERT_TRUE(memConn->query("CALL threads=1;")->isSuccess());
    {
        ASSERT_TRUE(memConn->query("CREATE SEQUENCE s1;")->isSuccess());
        auto res = memConn->query("MATCH (t:T) WITH t, nextval('s1') AS n "
                                  "WHERE t.id > 9990 RETURN count(*), min(n), max(n);");
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
        auto tuple = res->getNext();
        EXPECT_EQ(tuple->getValue(0)->getValue<int64_t>(), 10);
        EXPECT_EQ(tuple->getValue(1)->getValue<int64_t>(), 5);
        EXPECT_EQ(tuple->getValue(2)->getValue<int64_t>(), 5);
        auto curr = memConn->query("RETURN currval('s1');");
        ASSERT_TRUE(curr->isSuccess()) << curr->getErrorMessage();
        EXPECT_EQ(curr->getNext()->getValue(0)->getValue<int64_t>(), 5);
    }
    {
        ASSERT_TRUE(memConn->query("CREATE SEQUENCE s2;")->isSuccess());
        auto res = memConn->query("MATCH (t:T) WITH DISTINCT t.id AS id, nextval('s2') AS n "
                                  "WHERE id > 9990 RETURN count(*), min(n), max(n);");
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
        auto tuple = res->getNext();
        EXPECT_EQ(tuple->getValue(0)->getValue<int64_t>(), 10);
        EXPECT_EQ(tuple->getValue(1)->getValue<int64_t>(), 5);
        EXPECT_EQ(tuple->getValue(2)->getValue<int64_t>(), 5);
        auto curr = memConn->query("RETURN currval('s2');");
        ASSERT_TRUE(curr->isSuccess()) << curr->getErrorMessage();
        EXPECT_EQ(curr->getNext()->getValue(0)->getValue<int64_t>(), 5);
    }
}

TEST_F(OptimizerTest, FilterPushDownMarkCountInnerBuildAndPackedExtend) {
    // 1) MARK join (EXISTS subquery): probe-only predicate pushes to PRIMARY_KEY_SCAN.
    {
        const std::string q = "MATCH (a:person) WITH a, EXISTS { MATCH (a)-[:knows]->(:person) } "
                              "AS hasFriend WHERE a.ID = 0 RETURN a.ID, hasFriend";
        auto plan = getRoot(q);
        std::vector<planner::LogicalOperator*> scans;
        collectOperators(plan->getLastOperator().get(),
            planner::LogicalOperatorType::SCAN_NODE_TABLE, scans);
        bool foundPKScan = false;
        for (auto* op : scans) {
            if (op->constCast<planner::LogicalScanNodeTable>().getScanType() ==
                planner::LogicalScanNodeTableType::PRIMARY_KEY_SCAN) {
                foundPKScan = true;
                break;
            }
        }
        EXPECT_TRUE(foundPKScan) << plan->getLastOperator()->toString();
        auto res = conn->query(q);
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
        ASSERT_EQ(res->getNumTuples(), 1u);
        auto tuple = res->getNext();
        EXPECT_EQ(tuple->getValue(0)->getValue<int64_t>(), 0);
        EXPECT_TRUE(tuple->getValue(1)->getValue<bool>());
    }

    // 2) COUNT join (COUNT subquery): probe-only predicate pushes to PRIMARY_KEY_SCAN.
    {
        const std::string q = "MATCH (a:person) WITH a, COUNT { MATCH (a)-[:knows]->(:person) } "
                              "AS numFriends WHERE a.ID = 0 RETURN a.ID, numFriends";
        auto plan = getRoot(q);
        std::vector<planner::LogicalOperator*> scans;
        collectOperators(plan->getLastOperator().get(),
            planner::LogicalOperatorType::SCAN_NODE_TABLE, scans);
        bool foundPKScan = false;
        for (auto* op : scans) {
            if (op->constCast<planner::LogicalScanNodeTable>().getScanType() ==
                planner::LogicalScanNodeTableType::PRIMARY_KEY_SCAN) {
                foundPKScan = true;
                break;
            }
        }
        EXPECT_TRUE(foundPKScan) << plan->getLastOperator()->toString();
        auto res = conn->query(q);
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
        ASSERT_EQ(res->getNumTuples(), 1u);
        auto tuple = res->getNext();
        EXPECT_EQ(tuple->getValue(0)->getValue<int64_t>(), 0);
        EXPECT_EQ(tuple->getValue(1)->getValue<int64_t>(), 3);
    }

    // 3) INNER hash join build-side push: predicate on build-only column pushes into build scan.
    {
        const std::string q = "MATCH (a:person)-[:knows]->(b:person), (c:person)-[:knows]->(b) "
                              "WITH a, b, c WHERE c.ID = 0 RETURN count(*)";
        auto plan = getRoot(q);
        std::vector<planner::LogicalOperator*> scans;
        collectOperators(plan->getLastOperator().get(),
            planner::LogicalOperatorType::SCAN_NODE_TABLE, scans);
        bool foundPKScan = false;
        for (auto* op : scans) {
            if (op->constCast<planner::LogicalScanNodeTable>().getScanType() ==
                planner::LogicalScanNodeTableType::PRIMARY_KEY_SCAN) {
                foundPKScan = true;
                break;
            }
        }
        EXPECT_TRUE(foundPKScan) << plan->getLastOperator()->toString();
        auto res = conn->query(q);
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
        EXPECT_GT(res->getNext()->getValue(0)->getValue<int64_t>(), 0);
    }

    // 4) PACKED_EXTEND zone map pushdown with enable_packed_path_extend=true.
    {
        auto memDb = std::make_unique<main::Database>("", main::SystemConfig());
        auto memConn = std::make_unique<main::Connection>(memDb.get());
        ASSERT_TRUE(memConn->query("CREATE NODE TABLE N(id INT64, PRIMARY KEY(id));")->isSuccess());
        ASSERT_TRUE(memConn->query("CREATE REL TABLE E(FROM N TO N, w INT64);")->isSuccess());
        ASSERT_TRUE(memConn->query("UNWIND range(1, 10) AS i CREATE (:N {id: i});")->isSuccess());
        ASSERT_TRUE(
            memConn
                ->query("MATCH (a:N), (b:N) WHERE b.id = a.id + 1 CREATE (a)-[:E {w: a.id}]->(b);")
                ->isSuccess());
        ASSERT_TRUE(memConn->query("CALL enable_packed_path_extend=true;")->isSuccess());
        // Put the rel-property predicates after WITH (without projecting a.id/c.id so no
        // QUERY_PRIMARY_KEY_LOOKUP sits in between) so the MATCH plans PACKED_EXTEND and
        // FilterPushDownOptimizer pushes the edge predicates into PACKED_EXTEND's zone maps.
        const std::string q = "MATCH (a:N)-[r1:E]->(b:N)-[r2:E]->(c:N) "
                              "WITH r1, r2 WHERE r1.w > 3 AND r2.w < 8 "
                              "RETURN r1.w, r2.w";
        auto plan = TestRunner::getLogicalPlan(q, *memConn);
        std::vector<planner::LogicalOperator*> packedExtends;
        collectOperators(plan->getLastOperator().get(), planner::LogicalOperatorType::PACKED_EXTEND,
            packedExtends);
        ASSERT_FALSE(packedExtends.empty()) << plan->getLastOperator()->toString();
        bool hasZoneMapPredicate = false;
        for (auto* op : packedExtends) {
            for (const auto& predSet :
                op->constCast<planner::LogicalExtend>().getPropertyPredicates()) {
                if (!predSet.isEmpty()) {
                    hasZoneMapPredicate = true;
                    break;
                }
            }
        }
        EXPECT_TRUE(hasZoneMapPredicate) << plan->getLastOperator()->toString();
        auto res = memConn->query(q);
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
        EXPECT_EQ(res->getNumTuples(), 3u);
    }
}

TEST_F(OptimizerTest, InListIndexScanTest) {
    ASSERT_STREQ(getEncodedPlan("MATCH (a:person) WHERE a.ID IN [0, 2] RETURN a.fName;").c_str(),
        "IndexScan(a)");
    ASSERT_STREQ(
        getEncodedPlan("MATCH (a:person) WHERE a.ID IN [0, 2] OR a.age = 1 RETURN a.fName;")
            .c_str(),
        "Filter()S(a)");
    ASSERT_STREQ(
        getEncodedPlan("MATCH (a:person) WHERE a.fName IN ['Alice', 'Bob'] RETURN a.ID;").c_str(),
        "Filter()S(a)");
    // Not through a secondary ART index, whose lookups see other connections' uncommitted changes
    // (#1318).
    ASSERT_TRUE(
        conn->query("CREATE ART INDEX person_fname FOR (a:person) ON (a.fName);")->isSuccess());
    ASSERT_STREQ(
        getEncodedPlan("MATCH (a:person) WHERE a.fName IN ['Alice', 'Bob'] RETURN a.ID;").c_str(),
        "Filter()S(a)");
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE serial_user(id SERIAL, PRIMARY KEY(id));")->isSuccess());
    ASSERT_STREQ(getEncodedPlan("MATCH (u:serial_user) WHERE u.id IN [1, 3] RETURN u.id;").c_str(),
        "IndexScan(u)");
    // The estimate counts the keys of a cast list, as of any other, rather than taking the table.
    ASSERT_TRUE(conn->query("UNWIND range(1, 100) AS i CREATE (:serial_user);")->isSuccess());
    auto serialPlan =
        getRoot("EXPLAIN LOGICAL MATCH (u:serial_user) WHERE u.id IN [1, 3] RETURN u.id;");
    std::vector<planner::LogicalOperator*> scans;
    collectOperators(serialPlan->getLastOperator().get(),
        planner::LogicalOperatorType::SCAN_NODE_TABLE, scans);
    ASSERT_EQ(scans.size(), 1u);
    EXPECT_EQ(scans[0]->getCardinality(), 2u);

    auto prepared = conn->prepare("MATCH (a:person) WHERE a.ID IN $ids RETURN count(*);");
    auto idsParam = [](std::vector<int64_t> ids) {
        std::vector<std::unique_ptr<common::Value>> children;
        for (auto id : ids) {
            children.push_back(std::make_unique<common::Value>(id));
        }
        return common::Value(common::LogicalType::LIST(common::LogicalType::INT64()),
            std::move(children));
    };
    auto result = conn->execute(prepared.get(),
        std::make_pair(std::string("ids"), idsParam({0, 2, 3, 1000})));
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 3);
    // On eight rows planning the list again would cost more than its lookups save, so it stays a
    // scan, which isn't baked and serves every later list.
    EXPECT_FALSE(conn->getClientContext()
                     ->getCachedPreparedStatementManager()
                     .getCachedStatement(prepared->getName())
                     ->hasBakedParameters);
    result = conn->execute(prepared.get(), std::make_pair(std::string("ids"), idsParam({5})));
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 1);

    // DOUBLE keys take the primary-key index as other keys do, hash or ART.
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE hash_double(id DOUBLE, PRIMARY KEY(id));")->isSuccess());
    ASSERT_STREQ(
        getEncodedPlan("MATCH (d:hash_double) WHERE d.id IN [0.0, 2.5] RETURN d.id;").c_str(),
        "IndexScan(d)");
    ASSERT_TRUE(conn->query("CALL enable_default_hash_index=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE art_double(id DOUBLE, v DOUBLE, PRIMARY KEY(id));")
                    ->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE ART INDEX art_double_pk FOR (d:art_double) ON (d.id);")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE ART INDEX art_double_v FOR (d:art_double) ON (d.v);")->isSuccess());
    ASSERT_STREQ(
        getEncodedPlan("MATCH (d:art_double) WHERE d.id IN [0.0, 2.5] RETURN d.v;").c_str(),
        "IndexScan(d)");
    ASSERT_STREQ(
        getEncodedPlan("MATCH (d:art_double) WHERE d.v IN [0.0, 2.5] RETURN d.id;").c_str(),
        "Filter()S(d)");
}

TEST_F(OptimizerTest, InListIndexScanFollowsDroppedIndexes) {
    ASSERT_TRUE(conn->query("CREATE NODE TABLE indexed_in(id INT64, u INT64, PRIMARY KEY(id));")
                    ->isSuccess());
    ASSERT_TRUE(
        conn->query("UNWIND range(1, 10) AS i CREATE (:indexed_in {id: i, u: i});")->isSuccess());
    const auto byKey = "MATCH (n:indexed_in) WHERE n.id IN [2, 3, 99] RETURN n.u;";
    auto preparedByKey = conn->prepare(byKey);
    // Executes the statement and returns the plan it ran with.
    auto execute = [&](main::PreparedStatement& prepared) {
        auto result = conn->execute(&prepared);
        EXPECT_TRUE(result->isSuccess()) << result->getErrorMessage();
        EXPECT_EQ(result->getNumTuples(), 2u);
        auto* cached =
            conn->getClientContext()->getCachedPreparedStatementManager().getCachedStatement(
                prepared.getName());
        return planner::LogicalPlanUtil::encodeJoin(*cached->logicalPlan);
    };
    ASSERT_EQ(execute(*preparedByKey), "IndexScan(n)");
    // The cached plan names the dropped index; with in-memory hash index disabled, executing it
    // again re-plans as a scan.
    ASSERT_TRUE(conn->query("CALL enable_in_memory_hash_index=false;")->isSuccess());
    ASSERT_TRUE(conn->query("DROP INDEX indexed_in._PK;")->isSuccess());
    ASSERT_EQ(execute(*preparedByKey), "Filter()S(n)");
}

TEST_F(OptimizerTest, PostLimitLateMaterializationSingleLabel) {
    const std::string query =
        "MATCH (a:person) RETURN a.ID, a.fName ORDER BY a.age DESC, a.ID ASC LIMIT 3;";
    auto plan = getRoot(query);
    auto* root = plan->getLastOperator().get();
    std::vector<planner::LogicalOperator*> lookups;
    collectOperators(root, planner::LogicalOperatorType::QUERY_PRIMARY_KEY_LOOKUP, lookups);
    ASSERT_EQ(lookups.size(), 1u);
    auto& lookup = lookups[0]->constCast<planner::LogicalQueryPrimaryKeyLookup>();
    EXPECT_EQ(lookup.getTableIDs().size(), 1u);
    EXPECT_TRUE(scansNodeProperty(lookups[0], "a", "fName"));
    // The base scan must not scan the deferred property.
    std::vector<planner::LogicalOperator*> scans;
    collectOperators(root, planner::LogicalOperatorType::SCAN_NODE_TABLE, scans);
    for (auto* scan : scans) {
        EXPECT_FALSE(scansNodeProperty(scan, "a", "fName"));
    }

    auto optResult = conn->query(query);
    ASSERT_TRUE(optResult->isSuccess()) << optResult->getErrorMessage();
    auto optRows = TestHelper::convertResultToString(*optResult);
    ASSERT_TRUE(conn->query("CALL enable_plan_optimizer=false;")->isSuccess());
    auto unoptResult = conn->query(query);
    ASSERT_TRUE(unoptResult->isSuccess()) << unoptResult->getErrorMessage();
    auto unoptRows = TestHelper::convertResultToString(*unoptResult);
    ASSERT_TRUE(conn->query("CALL enable_plan_optimizer=true;")->isSuccess());
    EXPECT_EQ(optRows, unoptRows);
}

TEST_F(OptimizerTest, PostLimitLateMaterializationMultiLabel) {
    const std::string query = "MATCH (n:person:organisation) "
                              "RETURN n.ID, coalesce(n.fName, n.name) AS label "
                              "ORDER BY n.ID ASC LIMIT 5;";
    auto plan = getRoot(query);
    auto* root = plan->getLastOperator().get();
    std::vector<planner::LogicalOperator*> lookups;
    collectOperators(root, planner::LogicalOperatorType::QUERY_PRIMARY_KEY_LOOKUP, lookups);
    ASSERT_EQ(lookups.size(), 1u);
    auto& lookup = lookups[0]->constCast<planner::LogicalQueryPrimaryKeyLookup>();
    EXPECT_EQ(lookup.getTableIDs().size(), 2u);
    EXPECT_TRUE(scansNodeProperty(lookups[0], "n", "fName"));
    EXPECT_TRUE(scansNodeProperty(lookups[0], "n", "name"));

    auto optResult = conn->query(query);
    ASSERT_TRUE(optResult->isSuccess()) << optResult->getErrorMessage();
    auto optRows = TestHelper::convertResultToString(*optResult);
    ASSERT_TRUE(conn->query("CALL enable_plan_optimizer=false;")->isSuccess());
    auto unoptResult = conn->query(query);
    ASSERT_TRUE(unoptResult->isSuccess()) << unoptResult->getErrorMessage();
    auto unoptRows = TestHelper::convertResultToString(*unoptResult);
    ASSERT_TRUE(conn->query("CALL enable_plan_optimizer=true;")->isSuccess());
    EXPECT_EQ(optRows, unoptRows);
}

TEST_F(OptimizerTest, PostLimitLateMaterializationSkipsOptionalNode) {
    const std::string query = "MATCH (a:person) OPTIONAL MATCH (a)-[:studyAt]->(o:organisation) "
                              "RETURN a.ID, o.name ORDER BY a.ID ASC LIMIT 5;";
    auto plan = getRoot(query);
    auto* root = plan->getLastOperator().get();
    std::vector<planner::LogicalOperator*> lookups;
    collectOperators(root, planner::LogicalOperatorType::QUERY_PRIMARY_KEY_LOOKUP, lookups);
    for (auto* lookup : lookups) {
        EXPECT_FALSE(scansNodeProperty(lookup, "o", "name"));
    }

    auto optResult = conn->query(query);
    ASSERT_TRUE(optResult->isSuccess()) << optResult->getErrorMessage();
    auto optRows = TestHelper::convertResultToString(*optResult);
    ASSERT_TRUE(conn->query("CALL enable_plan_optimizer=false;")->isSuccess());
    auto unoptResult = conn->query(query);
    ASSERT_TRUE(unoptResult->isSuccess()) << unoptResult->getErrorMessage();
    auto unoptRows = TestHelper::convertResultToString(*unoptResult);
    ASSERT_TRUE(conn->query("CALL enable_plan_optimizer=true;")->isSuccess());
    EXPECT_EQ(optRows, unoptRows);
}

TEST_F(OptimizerTest, HashJoinPromotesCrossSideEqualityPredicate) {
    const std::string query = "MATCH (a:person)-[:knows]->(b:person) "
                              "WITH a, min(b.ID) AS minId "
                              "MATCH (a)-[:knows]->(c:person) "
                              "WHERE c.ID = minId "
                              "RETURN a.ID, c.fName "
                              "ORDER BY a.ID ASC;";
    auto plan = getRoot(query);
    auto* root = plan->getLastOperator().get();
    std::vector<planner::LogicalOperator*> joins;
    collectOperators(root, planner::LogicalOperatorType::HASH_JOIN, joins);
    bool foundPromotedJoin = false;
    for (auto* op : joins) {
        auto& join = op->constCast<planner::LogicalHashJoin>();
        if (join.getJoinType() == common::JoinType::INNER && join.getJoinConditions().size() >= 2) {
            foundPromotedJoin = true;
            break;
        }
    }
    EXPECT_TRUE(foundPromotedJoin);

    auto optResult = conn->query(query);
    ASSERT_TRUE(optResult->isSuccess()) << optResult->getErrorMessage();
    auto optRows = TestHelper::convertResultToString(*optResult);
    ASSERT_TRUE(conn->query("CALL enable_plan_optimizer=false;")->isSuccess());
    auto unoptResult = conn->query(query);
    ASSERT_TRUE(unoptResult->isSuccess()) << unoptResult->getErrorMessage();
    auto unoptRows = TestHelper::convertResultToString(*unoptResult);
    ASSERT_TRUE(conn->query("CALL enable_plan_optimizer=true;")->isSuccess());
    EXPECT_EQ(optRows, unoptRows);
}

TEST_F(OptimizerTest, LookupJoinDiscountsLargeFilteredOuter) {
    for (auto stmt :
        {
            "CREATE NODE TABLE lkp_big(id INT64, v INT64, PRIMARY KEY(id));",
            "CREATE NODE TABLE lkp_small_inner(id INT64, label STRING, PRIMARY KEY(id));",
            "CREATE REL TABLE lkp_big_to(FROM lkp_big TO lkp_small_inner);",
            "UNWIND range(0, 2999) AS i CREATE (:lkp_big {id: i, v: i});",
            "UNWIND range(0, 99) AS i CREATE (:lkp_small_inner {id: i, label: CAST(i AS STRING)});",
            "MATCH (b:lkp_big), (s:lkp_small_inner) WHERE b.id % 100 = s.id "
            "CREATE (b)-[:lkp_big_to]->(s);",
        }) {
        auto result = conn->query(stmt);
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    }
    const std::string query = "MATCH (b:lkp_big)-[:lkp_big_to]->(s:lkp_small_inner) "
                              "WHERE b.v >= 0 AND b.v < 3000 "
                              "RETURN count(s.label);";
    auto plan = getRoot(query);
    EXPECT_EQ(countLookups(plan->getLastOperator().get()), 0u);
    auto result = conn->query(query);
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 3000);
}

TEST_F(OptimizerTest, CountComparedWithZeroStopsAtFirstRow) {
    auto capped = [&](const std::string& query) {
        auto plan = getRoot(query);
        return hasOperatorType(plan->getLastOperator().get(), planner::LogicalOperatorType::LIMIT);
    };
    EXPECT_TRUE(capped("MATCH (a:person)-[:knows]->(b:person) RETURN count(DISTINCT b.fName) > 0"));
    EXPECT_TRUE(capped("MATCH (a:person) WHERE a.age > 20 RETURN count(*) = 0"));
    EXPECT_TRUE(capped("MATCH (a:person) WHERE a.age > 20 RETURN 0 < count(*), count(*) >= 1"));
    EXPECT_TRUE(capped("MATCH (a:person) RETURN count(*) <> 0, count(*) < 1, count(*) <= 0"));
    EXPECT_TRUE(capped("MATCH (a:person) RETURN 1 > count(*), 0 >= count(*), 1 <= count(*)"));
    EXPECT_TRUE(capped("RETURN EXISTS { MATCH (a:person)-[:knows]->(b:person) WHERE b.age > 20 }"));
    EXPECT_FALSE(capped("MATCH (a:person) WHERE a.age > 20 RETURN count(*) > 1"));
    EXPECT_FALSE(capped("MATCH (a:person) WHERE a.age > 20 RETURN count(*) >= 2"));
    EXPECT_FALSE(capped("MATCH (a:person) RETURN count(*) = 1"));
    EXPECT_FALSE(capped("MATCH (a:person) RETURN count(*) <> 1"));
    EXPECT_FALSE(capped("MATCH (a:person) RETURN count(*) <= 1"));
    EXPECT_FALSE(capped("MATCH (a:person) RETURN count(*) < 2"));
    EXPECT_FALSE(capped("MATCH (a:person) RETURN count(*) > 1.5"));
    EXPECT_FALSE(capped("RETURN count(*) > 0"));
    EXPECT_FALSE(capped("UNWIND range(1, 5) AS i WITH i WHERE random() >= 0 RETURN count(*) > 0"));
    EXPECT_FALSE(capped("MATCH (a:person) RETURN count(gen_random_uuid()) > 0"));
    EXPECT_FALSE(capped("MATCH (a:person) WHERE setseed(0.1) IS NULL RETURN count(*) > 0"));
    EXPECT_FALSE(capped("MATCH (a:person)-[:knows*1..2 (r, n | WHERE r.comments IS NOT NULL OR "
                        "random() < 2.0)]->(b:person) RETURN count(*) > 0"));
    // A guard that holds without the rel-predicate check: a node predicate is planned as a FILTER
    // below the recursive extend.
    EXPECT_FALSE(
        capped("MATCH (a:person)-[:knows*1..2 (r, n | WHERE n.age > random())]->(b:person) RETURN "
               "count(*) > 0"));
    ASSERT_TRUE(conn->query("CREATE SEQUENCE exist_seq")->isSuccess());
    const std::string volatileKey = "UNWIND range(1, 5) AS i MATCH (a:person) WHERE a.ID = i + "
                                    "nextval('exist_seq') RETURN count(*) > 0";
    EXPECT_TRUE(hasOperatorType(getRoot(volatileKey)->getLastOperator().get(),
        planner::LogicalOperatorType::QUERY_PRIMARY_KEY_LOOKUP));
    EXPECT_FALSE(capped(volatileKey));
    EXPECT_FALSE(capped("MATCH (a:person) WHERE a.age > 20 RETURN count(*) > 0, count(*)"));
    EXPECT_FALSE(capped("MATCH (a:person) RETURN count(a.age) > 0, count(a.fName) > 0"));
    EXPECT_FALSE(capped("MATCH (a:person) RETURN count(*) > 0, count(a.age) > 0"));
    EXPECT_FALSE(capped("MATCH (a:person) RETURN a.gender, count(*) > 0"));
    EXPECT_FALSE(capped("MATCH (a:person) RETURN sum(a.age) > 0"));
}

TEST_F(OptimizerTest, CountComparedWithZeroKeepsStoredCounts) {
    auto answeredBy = [&](const std::string& query, planner::LogicalOperatorType type) {
        auto plan = getRoot(query);
        auto* root = plan->getLastOperator().get();
        return hasOperatorType(root, type) &&
               !hasOperatorType(root, planner::LogicalOperatorType::LIMIT);
    };
    EXPECT_TRUE(answeredBy("MATCH (a:person)-[:knows]->(b:person) WHERE true RETURN count(*) > 0",
        planner::LogicalOperatorType::COUNT_REL_TABLE));
    // The degree table needs the primary-key scan that filter push-down makes. The CSR declaration
    // states that each key is its node's offset.
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE exist_user(id INT64, PRIMARY KEY(id));")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:exist_user {id: 0}), (:exist_user {id: 1});")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE REL TABLE exist_follows(FROM exist_user TO exist_user);")->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (a:exist_user), (b:exist_user) WHERE a.id = 0 AND b.id = 1 "
                            "CREATE (a)-[:exist_follows]->(b);")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("ALTER TABLE exist_user SET SORTED BY (id ASC) CSR;")->isSuccess());
    for (auto [id, expected] : {std::pair{0, true}, std::pair{1, false}}) {
        auto query = std::format(
            "MATCH (a:exist_user)-[:exist_follows]->(b) WHERE a.id = {} RETURN count(*) > 0", id);
        EXPECT_TRUE(answeredBy(query, planner::LogicalOperatorType::REL_DEGREE_TABLE)) << query;
        auto result = conn->query(query);
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        EXPECT_EQ(result->getNext()->getValue(0)->getValue<bool>(), expected) << query;
    }
    // count(NULL) counts nothing, so the stored degree must not answer it.
    auto countNull = conn->query(
        "MATCH (a:exist_user)-[:exist_follows]->(b) WHERE a.id = 0 RETURN count(NULL) > 0");
    ASSERT_TRUE(countNull->isSuccess()) << countNull->getErrorMessage();
    EXPECT_FALSE(countNull->getNext()->getValue(0)->getValue<bool>());
}

TEST_F(OptimizerTest, CountComparedWithZeroReexecutesPreparedPlan) {
    auto check = [&](const std::string& query, std::vector<std::pair<int64_t, bool>> cases) {
        auto prepared = conn->prepare(query);
        ASSERT_TRUE(prepared->isSuccess()) << prepared->getErrorMessage();
        for (auto [k, expected] : cases) {
            auto result = conn->execute(prepared.get(), std::make_pair(std::string("k"), k));
            ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
            EXPECT_EQ(result->getNext()->getValue(0)->getValue<bool>(), expected)
                << query << ", k = " << k;
        }
    };
    check("MATCH (a:person) WHERE a.age > $k RETURN count(*) > 0",
        {{0, true}, {1000, false}, {0, true}});
    // Compared with a parameter, the count is not capped: the next execution may need it all.
    check("MATCH (a:person) RETURN count(*) > $k", {{0, true}, {5, true}, {100, false}, {7, true}});
}

TEST_F(OptimizerTest, CountComparedWithZeroKeepsRandomDraws) {
    auto nextDrawAfter = [&](const std::string& query) {
        EXPECT_TRUE(conn->query("RETURN setseed(0.25)")->isSuccess());
        EXPECT_TRUE(conn->query(query)->isSuccess()) << query;
        return conn->query("RETURN random()")->getNext()->getValue(0)->getValue<double>();
    };
    EXPECT_EQ(nextDrawAfter(
                  "UNWIND range(1, 5) AS i WITH i, random() AS r WHERE r >= 0 RETURN count(*) > 0"),
        nextDrawAfter("UNWIND range(1, 5) AS i RETURN i, random()"));
    ASSERT_TRUE(conn->query("CALL threads=1")->isSuccess());
    const std::string pattern =
        "MATCH (a:person)-[:knows*1..2 (r, n | WHERE random() < size(r.comments))]->(b:person) ";
    EXPECT_EQ(nextDrawAfter(pattern + "RETURN count(*) > 0"),
        nextDrawAfter(pattern + "RETURN count(*) > 1"));
}

TEST_F(OptimizerTest, CountOfValueComparedWithZeroSkipsNulls) {
    auto filtersNulls = [&](const std::string& query) {
        auto plan = getRoot(query);
        auto* filter = findFilter(plan->getLastOperator().get());
        return filter != nullptr &&
               filter->getPredicate()->expressionType == common::ExpressionType::IS_NOT_NULL;
    };
    EXPECT_TRUE(filtersNulls("MATCH (a:person) RETURN count(a.age) > 0"));
    EXPECT_TRUE(filtersNulls(
        "MATCH (a:person) OPTIONAL MATCH (a)-[:knows]->(b:person) RETURN count(b.ID) > 0"));
    EXPECT_FALSE(filtersNulls("MATCH (a:person) RETURN count(a.ID) > 0"));
    EXPECT_FALSE(filtersNulls("MATCH (a:person)-[:knows]->(b:person) RETURN count(b) > 0"));
}

TEST_F(OptimizerTest, ExistenceCheckOverCycleExtendsInOnePipeline) {
    auto pipelined = [&](const std::string& query) {
        auto plan = getRoot(query);
        auto* root = plan->getLastOperator().get();
        return hasOperatorType(root, planner::LogicalOperatorType::EXTEND) &&
               !hasOperatorType(root, planner::LogicalOperatorType::HASH_JOIN) &&
               !hasOperatorType(root, planner::LogicalOperatorType::INTERSECT);
    };
    const std::string pattern =
        "(a:person)-[:studyAt]->(o:organisation)<-[:workAt]-(b:person), (a)-[:knows]->(b) ";
    const std::string cycle = "MATCH " + pattern;
    // Every table here fits in one morsel, which feeds one thread.
    ASSERT_TRUE(conn->query("CALL threads=1;")->isSuccess());
    EXPECT_TRUE(pipelined(cycle + "RETURN count(*) > 0"));
    EXPECT_TRUE(pipelined("RETURN EXISTS { " + cycle + "}"));
    EXPECT_TRUE(
        pipelined("MATCH (a:person)-[:knows]->(b:person)-[:knows]->(a) RETURN count(*) = 0"));
    EXPECT_FALSE(pipelined(cycle + "RETURN count(*)"));
    EXPECT_FALSE(pipelined("RETURN COUNT { " + cycle + "}"));
    // Only a MATCH that starts a query part without writes is planned this way.
    EXPECT_FALSE(pipelined("OPTIONAL " + cycle + "RETURN count(*) > 0"));
    EXPECT_FALSE(pipelined("UNWIND [1] AS x " + cycle + "RETURN count(*) > 0"));
    EXPECT_FALSE(pipelined(cycle + "UNWIND [1] AS x RETURN count(*) > 0"));
    EXPECT_FALSE(pipelined("MATCH (m:movies) WITH count(*) AS n " + cycle + "RETURN count(*) > 0"));
    EXPECT_FALSE(pipelined(cycle + "CREATE (:movies {name: 'x'}) RETURN count(*) > 0"));
    // The names of the copy nodes are checked against the pipeline's own query graph only.
    EXPECT_FALSE(pipelined("MATCH (m:movies), " + pattern + "RETURN count(*) > 0"));
    // The intersect plan's estimated cost is far below the pipeline's.
    EXPECT_FALSE(pipelined("MATCH (a:person)-[:knows]->(b:person)-[:knows]->(c:person), "
                           "(a)-[:knows]->(c) RETURN count(*) > 0"));
    EXPECT_FALSE(pipelined("MATCH (a:person)-[e1:knows]->(b:person)-[e2:knows]->(a) "
                           "HINT ((a JOIN e1) JOIN b) JOIN e2 RETURN count(*) > 0"));
    EXPECT_FALSE(pipelined(cycle + "WHERE random() >= 0 RETURN count(*) > 0"));
    EXPECT_FALSE(pipelined(cycle + "WHERE a.age > random() RETURN count(*) > 0"));
    // The pipeline scans only its first node, so no other node can have its properties read.
    EXPECT_FALSE(pipelined(cycle + "WHERE a.age < b.age RETURN count(*) > 0"));
    EXPECT_FALSE(pipelined(
        "MATCH (a:person)-[:knows]->(b:person), (b)-[:knows*1..2]->(a) RETURN count(*) > 0"));
    // Of the filters on the start, only a primary key compared with a constant makes the pipeline
    // cheaper.
    EXPECT_TRUE(pipelined(cycle + "WHERE a.ID = 0 RETURN count(*) > 0"));
    EXPECT_FALSE(pipelined(cycle + "WHERE a.ID = a.age RETURN count(*) > 0"));
    EXPECT_FALSE(pipelined(cycle + "WHERE a.fName <> 'x' AND a.age % 2 >= 0 AND "
                                   "a.eyeSight <> 1.0 RETURN count(*) > 0"));
    for (auto query : {"CREATE NODE TABLE fm_p(id INT64 PRIMARY KEY);",
             "CREATE REL TABLE fm_k(FROM fm_p TO fm_p, w INT64);",
             "CREATE REL TABLE fm_e(FROM fm_p TO fm_p);",
             "CREATE REL TABLE fm_kf(FROM fm_p TO fm_p) WITH (storage_direction = 'fwd');",
             "UNWIND range(1, 5) AS i CREATE (:fm_p {id: i});",
             "UNWIND [{s: 1, d: 2, w: 1}, {s: 2, d: 3, w: 2}, {s: 1, d: 3, w: 7}, "
             "{s: 3, d: 4, w: 3}, {s: 4, d: 5, w: 9}, {s: 2, d: 4, w: 4}] AS r "
             "MATCH (a:fm_p), (b:fm_p) WHERE a.id = r.s AND b.id = r.d "
             "CREATE (a)-[:fm_k {w: r.w}]->(b);",
             "MATCH (a:fm_p)-[:fm_k]->(b:fm_p) CREATE (a)-[:fm_kf]->(b);"}) {
        ASSERT_TRUE(conn->query(query)->isSuccess()) << query;
    }
    auto check = [&](const std::string& query, bool pipeline, bool expected) {
        EXPECT_EQ(pipelined(query), pipeline) << query;
        auto result = conn->query(query);
        ASSERT_TRUE(result->isSuccess()) << query << ": " << result->getErrorMessage();
        EXPECT_EQ(result->getNext()->getValue(0)->getValue<bool>(), expected) << query;
    };
    // The rel that closes the cycle is the pipeline's last extend.
    auto closingRel = [&](const std::string& query) {
        auto plan = getRoot(query);
        auto* op = plan->getLastOperator().get();
        while (op->getOperatorType() != planner::LogicalOperatorType::EXTEND) {
            if (op->getNumChildren() == 0) {
                return std::string();
            }
            op = op->getChild(0).get();
        }
        return op->constCast<planner::LogicalExtend>().getRel()->getVariableName();
    };
    // Closing rels over a table stored in one direction, and with a property filter.
    check("MATCH (a:fm_p)-[:fm_kf]->(b:fm_p)-[:fm_kf]->(c:fm_p), (a)-[:fm_kf]->(c) RETURN "
          "count(*) > 0",
        true, true);
    check("MATCH (a:fm_p)-[:fm_kf]->(b:fm_p)<-[:fm_kf]-(c:fm_p), (c)-[:fm_kf]->(a) RETURN "
          "count(*) > 0",
        true, true);
    const std::string closingFilter =
        "MATCH (a:fm_p)-[e:fm_k]->(b:fm_p), (a)-[:fm_k]->(b) WHERE e.w > ";
    EXPECT_EQ(closingRel(closingFilter + "5 RETURN count(*) > 0"), "e");
    check(closingFilter + "5 RETURN count(*) > 0", true, true);
    check(closingFilter + "50 RETURN count(*) > 0", true, false);
    // The pipeline names its copy of b `_0__2_b`, the internal name of a variable written `_2_b`.
    check("MATCH (x:fm_p)-[:fm_k]->(b:fm_p), (x)-[:fm_k]->(b) RETURN count(*) > 0", true, true);
    check("MATCH (_2_b:fm_p)-[:fm_k]->(b:fm_p), (_2_b)-[:fm_k]->(b) RETURN count(*) > 0", false,
        true);
    // Rels created in the open transaction close cycles until the rollback, read by the first
    // extend and by the closing one.
    const std::string uncommittedFirst =
        "MATCH (a:fm_p)-[:fm_e]->(b:fm_p), (b)-[:fm_k]->(a) RETURN count(*) > 0";
    const std::string uncommittedClosing =
        "MATCH (b:fm_p)-[e:fm_k]->(a:fm_p), (a)-[:fm_k]->(b) WHERE e.w = 6 RETURN count(*) > 0";
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (a:fm_p), (b:fm_p) WHERE a.id = 4 AND b.id = 2 "
                            "CREATE (a)-[:fm_e]->(b), (a)-[:fm_k {w: 6}]->(b);")
                    ->isSuccess());
    check(uncommittedFirst, true, true);
    EXPECT_EQ(closingRel(uncommittedClosing), "e");
    check(uncommittedClosing, true, true);
    ASSERT_TRUE(conn->query("ROLLBACK;")->isSuccess());
    check(uncommittedFirst, true, false);
    check(uncommittedClosing, true, false);
    // The start scan has one morsel, so three of the four threads would stay idle.
    ASSERT_TRUE(conn->query("CALL threads=4;")->isSuccess());
    EXPECT_FALSE(pipelined(cycle + "RETURN count(*) > 0"));
    // A start of 4,100 rows is three morsels in a read, but one in a write transaction, whose scan
    // does not cut node groups.
    for (auto query : {"CREATE NODE TABLE fm_w(id INT64 PRIMARY KEY);",
             "CREATE REL TABLE fm_wr(FROM fm_w TO fm_w);",
             "UNWIND range(0, 4099) AS i CREATE (:fm_w {id: i});",
             "MATCH (a:fm_w), (b:fm_w) WHERE b.id = a.id + 1 CREATE (a)-[:fm_wr]->(b);",
             "MATCH (a:fm_w), (b:fm_w) WHERE a.id % 7 = 1 AND b.id = a.id - 1 "
             "CREATE (a)-[:fm_wr]->(b);"}) {
        ASSERT_TRUE(conn->query(query)->isSuccess()) << query;
    }
    const std::string twoCycle =
        "MATCH (a:fm_w)-[:fm_wr]->(b:fm_w)-[:fm_wr]->(a) RETURN count(*) > 0";
    EXPECT_TRUE(pipelined(twoCycle));
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    EXPECT_FALSE(pipelined(twoCycle));
    ASSERT_TRUE(conn->query("ROLLBACK;")->isSuccess());
}

} // namespace testing
} // namespace lbug
