#include <string>

#include "common/enums/join_type.h"
#include "gtest/gtest.h"
#include "main/connection.h"
#include "main/database.h"
#include "planner/operator/logical_hash_join.h"
#include "planner/operator/logical_operator.h"
#include "planner/operator/logical_plan.h"
#include "test_runner/test_runner.h"

namespace lbug {
namespace testing {

using common::JoinType;

// A subquery inside an expression that a later projection or filter reuses is planned once. Each
// query keeps the correlated property in scope, so planning the subquery twice would still give
// the right rows; only the plan shows it.
class SubqueryReuseTest : public ::testing::Test {
protected:
    void SetUp() override {
        database = std::make_unique<main::Database>("", main::SystemConfig());
        conn = std::make_unique<main::Connection>(database.get());
        for (auto query : {"CREATE NODE TABLE A(id INT64 PRIMARY KEY, val INT64);",
                 "CREATE NODE TABLE B(id INT64 PRIMARY KEY);",
                 "CREATE (:A {id: 1, val: 10}), (:A {id: 2, val: 20});",
                 "CREATE (:B {id: 10}), (:B {id: 30});"}) {
            ASSERT_TRUE(conn->query(query)->isSuccess());
        }
    }

    uint64_t countHashJoins(const std::string& query, JoinType joinType) {
        auto plan = TestRunner::getLogicalPlan(query, *conn);
        return countHashJoins(plan->getLastOperator().get(), joinType);
    }

    static uint64_t countHashJoins(planner::LogicalOperator* op, JoinType joinType) {
        uint64_t count = 0;
        if (op->getOperatorType() == planner::LogicalOperatorType::HASH_JOIN &&
            op->constCast<planner::LogicalHashJoin>().getJoinType() == joinType) {
            count++;
        }
        for (auto i = 0u; i < op->getNumChildren(); ++i) {
            count += countHashJoins(op->getChild(i).get(), joinType);
        }
        return count;
    }

    std::unique_ptr<main::Database> database;
    std::unique_ptr<main::Connection> conn;
};

TEST_F(SubqueryReuseTest, CountInExpressionUnderOrderBy) {
    EXPECT_EQ(countHashJoins("MATCH (a:A) RETURN a.val, "
                             "COUNT { MATCH (b:B) WHERE b.id > a.val } + 1 AS c ORDER BY a.val",
                  JoinType::COUNT),
        1u);
}

TEST_F(SubqueryReuseTest, CountInExpressionFilteredAfterWith) {
    EXPECT_EQ(countHashJoins("MATCH (a:A) WITH a, "
                             "COUNT { MATCH (b:B) WHERE b.id > a.val } + 1 AS c "
                             "WHERE c > 1 RETURN a.id, c",
                  JoinType::COUNT),
        1u);
}

TEST_F(SubqueryReuseTest, NotExistsUnderOrderBy) {
    EXPECT_EQ(countHashJoins("MATCH (a:A) RETURN a.val, "
                             "NOT EXISTS { MATCH (b:B) WHERE b.id > a.val } AS e ORDER BY a.val",
                  JoinType::MARK),
        1u);
}

} // namespace testing
} // namespace lbug
