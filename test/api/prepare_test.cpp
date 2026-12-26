#include <algorithm>
#include <atomic>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <thread>
#include <tuple>
#include <vector>

#include "api_test/api_test.h"
#include "catalog/catalog.h"
#include "common/vector/value_vector.h"
#include "function/gds/gds.h"
#include "planner/operator/logical_plan.h"
#include "planner/operator/sip/logical_semi_masker.h"
#include "processor/operator/aggregate/packed_filtered_count.h"
#include "processor/physical_plan.h"
#include "processor/result/factorized_table.h"

using namespace lbug::common;
using namespace lbug::main;
using namespace lbug::processor;
using namespace lbug::testing;

static void checkTuple(lbug::processor::FlatTuple* tuple, const std::string& groundTruth) {
    ASSERT_STREQ(tuple->toString().c_str(), groundTruth.c_str());
}

TEST_F(ApiTest, issueTest1) {
    conn->query("CREATE NODE TABLE T(id SERIAL, name STRING, PRIMARY KEY(id));");
    conn->query("CREATE (t:T {name: \"foo\"});");
    auto preparedStatement = conn->prepare("MATCH (t:T {id: $p}) return t.name;");
    auto result = conn->execute(preparedStatement.get(), std::make_pair(std::string("p"), 0));
    ASSERT_TRUE(result->hasNext());
    checkTuple(result->getNext().get(), "foo\n");
    ASSERT_FALSE(result->hasNext());
}

TEST_F(ApiTest, issueTest2) {
    conn->query("CREATE NODE TABLE NodeOne(id INT64, name STRING, PRIMARY KEY(id));");
    conn->query("CREATE NODE TABLE NodeTwo(id INT64, name STRING, PRIMARY KEY(id));");
    conn->query("CREATE Rel TABLE RelA(from NodeOne to NodeOne);");
    conn->query("CREATE Rel TABLE RelB(from NodeTwo to NodeOne, name String);");
    conn->query("CREATE (t: NodeOne {id:1, name: \"Alice\"});");
    conn->query("CREATE (t: NodeOne {id:2, name: \"Jack\"});");
    conn->query("CREATE (t: NodeTwo {id:3, name: \"Bob\"});");
    auto preparedStatement = conn->prepare("MATCH (a:NodeOne { id: $a_id }),"
                                           "(b:NodeTwo { id: $b_id }),"
                                           "(c: NodeOne{ id: $c_id } )"
                                           " MERGE"
                                           " (a)-[:RelA]->(c),"
                                           " (b)-[r:RelB { name: $my_param }]->(c)"
                                           " return r.name;");
    auto result = conn->execute(preparedStatement.get(), std::make_pair(std::string("a_id"), 1),
        std::make_pair(std::string("b_id"), 3), std::make_pair(std::string("c_id"), 2),
        std::make_pair(std::string("my_param"), "friend"));
    ASSERT_TRUE(result->hasNext());
    checkTuple(result->getNext().get(), "friend\n");
    ASSERT_FALSE(result->hasNext());
}

TEST_F(ApiTest, issueTest) {
    auto preparedStatement = conn->prepare("RETURN $1 + 1;");
    auto result =
        conn->execute(preparedStatement.get(), std::make_pair(std::string("1"), (int8_t)1));
    ASSERT_TRUE(result->hasNext());
    checkTuple(result->getNext().get(), "2\n");
    ASSERT_FALSE(result->hasNext());
}

TEST_F(ApiTest, MultiParamsPrepare) {
    auto preparedStatement = conn->prepare(
        "MATCH (a:person) WHERE a.fName STARTS WITH $n OR a.fName CONTAINS $xx RETURN COUNT(*)");
    auto result = conn->execute(preparedStatement.get(), std::make_pair(std::string("n"), "A"),
        std::make_pair(std::string("xx"), "ooq"));
    ASSERT_TRUE(result->hasNext());
    checkTuple(result->getNext().get(), "2\n");
    ASSERT_FALSE(result->hasNext());
}

// Patterns are compiled once and cached per evaluator; a re-execution with another value must
// not match against the previous execution's pattern.
TEST_F(ApiTest, RepeatedExecuteRegexpParameter) {
    auto preparedStatement = conn->prepare(
        "MATCH (a:person) WHERE regexp_matches(a.fName, $p) AND a.fName =~ $q "
        "RETURN a.fName, regexp_extract(a.fName, $p), regexp_extract_all(a.fName, $p), "
        "regexp_split_to_array(a.fName, $p), regexp_replace(a.fName, $p, '#') "
        "ORDER BY a.fName");
    auto check = [&](const std::string& p, const std::string& q, const std::string& expected) {
        auto result = conn->execute(preparedStatement.get(), std::make_pair(std::string("p"), p),
            std::make_pair(std::string("q"), q));
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        ASSERT_TRUE(result->hasNext());
        checkTuple(result->getNext().get(), expected);
        ASSERT_FALSE(result->hasNext());
    };
    check("^Al", "A.*", "Alice|Al|[Al]|[ice]|#ice\n");
    check("^Bo", "B.*", "Bob|Bo|[Bo]|[b]|#b\n");
    check("^Al", "A.*", "Alice|Al|[Al]|[ice]|#ice\n");
}

TEST_F(ApiTest, PrepareBool) {
    auto preparedStatement =
        conn->prepare("MATCH (a:person) WHERE a.isStudent = $1 RETURN COUNT(*)");
    auto result = conn->execute(preparedStatement.get(), std::make_pair(std::string("1"), true));
    ASSERT_TRUE(result->hasNext());
    checkTuple(result->getNext().get(), "3\n");
    ASSERT_FALSE(result->hasNext());
}

TEST_F(ApiTest, PrepareInt) {
    auto preparedStatement = conn->prepare("MATCH (a:person) WHERE a.age = 35 RETURN a.age + $1");
    auto result =
        conn->execute(preparedStatement.get(), std::make_pair(std::string("1"), (int64_t)10));
    ASSERT_TRUE(result->hasNext());
    checkTuple(result->getNext().get(), "45\n");
    ASSERT_FALSE(result->hasNext());
}

TEST_F(ApiTest, PrepareDouble) {
    auto preparedStatement =
        conn->prepare("MATCH (a:person) WHERE a.age = 35 RETURN a.eyeSight + $1");
    auto result =
        conn->execute(preparedStatement.get(), std::make_pair(std::string("1"), (double)10.5));
    ASSERT_TRUE(result->hasNext());
    checkTuple(result->getNext().get(), "15.500000\n");
    ASSERT_FALSE(result->hasNext());
}

TEST_F(ApiTest, PrepareString) {
    auto preparedStatement =
        conn->prepare("MATCH (a:person) WHERE a.fName STARTS WITH $n RETURN COUNT(*)");
    auto result = conn->execute(preparedStatement.get(), std::make_pair(std::string("n"), "A"));
    ASSERT_TRUE(result->hasNext());
    checkTuple(result->getNext().get(), "1\n");
    ASSERT_FALSE(result->hasNext());
}

TEST_F(ApiTest, PrepareDate) {
    auto preparedStatement =
        conn->prepare("MATCH (a:person) WHERE a.birthdate = $n RETURN COUNT(*)");
    auto result = conn->execute(preparedStatement.get(),
        std::make_pair(std::string("n"), Date::fromDate(1900, 1, 1)));
    ASSERT_TRUE(result->hasNext());
    checkTuple(result->getNext().get(), "2\n");
    ASSERT_FALSE(result->hasNext());
}

TEST_F(ApiTest, PrepareTimestamp) {
    auto preparedStatement =
        conn->prepare("MATCH (a:person) WHERE a.registerTime = $n RETURN COUNT(*)");
    auto date = Date::fromDate(2011, 8, 20);
    auto time = Time::fromTime(11, 25, 30);
    auto result = conn->execute(preparedStatement.get(),
        std::make_pair(std::string("n"), Timestamp::fromDateTime(date, time)));
    ASSERT_TRUE(result->hasNext());
    checkTuple(result->getNext().get(), "1\n");
    ASSERT_FALSE(result->hasNext());
}

TEST_F(ApiTest, PrepareInterval) {
    auto preparedStatement =
        conn->prepare("MATCH (a:person) WHERE a.lastJobDuration = $n RETURN COUNT(*)");
    std::string intervalStr = "3 years 2 days 13 hours 2 minutes";
    auto result = conn->execute(preparedStatement.get(),
        std::make_pair(std::string("n"),
            Interval::fromCString(intervalStr.c_str(), intervalStr.length())));
    ASSERT_TRUE(result->hasNext());
    checkTuple(result->getNext().get(), "2\n");
    ASSERT_FALSE(result->hasNext());
}

TEST_F(ApiTest, PrepareDefaultParam) {
    auto preparedStatement = conn->prepare("RETURN to_int8($1)");
    auto result = conn->execute(preparedStatement.get(), std::make_pair(std::string("1"), "1"));
    ASSERT_TRUE(result->hasNext());
    checkTuple(result->getNext().get(), "1\n");
    ASSERT_FALSE(result->hasNext());
    preparedStatement = conn->prepare("RETURN size($1)");
    result = conn->execute(preparedStatement.get(), std::make_pair(std::string("1"), 1));
    ASSERT_TRUE(result->hasNext());
    checkTuple(result->getNext().get(), "1\n");
}

TEST_F(ApiTest, PrepareDefaultListParam) {
    auto preparedStatement = conn->prepare("RETURN [1, $1]");
    auto result =
        conn->execute(preparedStatement.get(), std::make_pair(std::string("1"), (int64_t)1));
    ASSERT_TRUE(result->hasNext());
    checkTuple(result->getNext().get(), "[1,1]\n");
    result = conn->execute(preparedStatement.get(), std::make_pair(std::string("1"), "as"));
    ASSERT_FALSE(result->isSuccess());
    ASSERT_STREQ(result->getErrorMessage().c_str(),
        "Binder exception: Expression $1 has data type STRING but expected INT64. Implicit cast is "
        "not supported.");
    preparedStatement = conn->prepare("RETURN [$1]");
    result = conn->execute(preparedStatement.get(), std::make_pair(std::string("1"), "as"));
    ASSERT_TRUE(result->hasNext());
    checkTuple(result->getNext().get(), "[as]\n");
    preparedStatement = conn->prepare("RETURN [to_int32($1)]");
    result = conn->execute(preparedStatement.get(), std::make_pair(std::string("1"), "10"));
    ASSERT_TRUE(result->hasNext());
    checkTuple(result->getNext().get(), "[10]\n");
}

TEST_F(ApiTest, PrepareDefaultStructParam) {
    auto preparedStatement = conn->prepare("RETURN {a:$1}");
    auto result = conn->execute(preparedStatement.get(), std::make_pair(std::string("1"), "10"));
    ASSERT_TRUE(result->hasNext());
    checkTuple(result->getNext().get(), "{a: 10}\n");
    result = conn->execute(preparedStatement.get(), std::make_pair(std::string("1"), 1));
    ASSERT_TRUE(result->isSuccess());
    ASSERT_TRUE(result->hasNext());
    checkTuple(result->getNext().get(), "{a: 1}\n");
}

TEST_F(ApiTest, PrepareDefaultMapParam) {
    auto preparedStatement = conn->prepare("RETURN map([$1], [$2])");
    auto result = conn->execute(preparedStatement.get(), std::make_pair(std::string("1"), "10"),
        std::make_pair(std::string("2"), "abc"));
    ASSERT_TRUE(result->hasNext());
    checkTuple(result->getNext().get(), "{10=abc}\n");
}

TEST_F(ApiTest, PrepareDefaultUnionParam) {
    auto preparedStatement = conn->prepare("RETURN union_value(a := $1)");
    auto result = conn->execute(preparedStatement.get(), std::make_pair(std::string("1"), "10"));
    ASSERT_TRUE(result->hasNext());
    checkTuple(result->getNext().get(), "10\n");
}

TEST_F(ApiTest, PrepareLargeJoin) {
    auto preparedStatement = conn->prepare(
        " MATCH "
        "(:person)-[:knows]->(:person)-[:knows]->(:person)-[:knows]->(:person)-[:knows]->(:person)-"
        "[:knows]->(:person)-[:knows]->(:person)-[:knows]->(:person)-[:knows]->(:person)-[:knows]->"
        "(:person)-[:knows]->(:person)-[:knows]->(:person)-[:knows]->(:person)-[:knows]->(:person)-"
        "[:knows]->(:person)-[:knows]->(:person)-[:knows]->(:person) RETURN COUNT(*)");
    ASSERT_TRUE(preparedStatement->isSuccess());
}

TEST_F(ApiTest, ParamNotExist) {
    auto preparedStatement =
        conn->prepare("MATCH (a:person) WHERE a.fName STARTS WITH $n RETURN COUNT(*)");
    auto result = conn->execute(preparedStatement.get(), std::make_pair(std::string("a"), "A"));
    ASSERT_FALSE(result->isSuccess());
    ASSERT_STREQ("Parameter n not found.", result->getErrorMessage().c_str());
    result = conn->execute(preparedStatement.get(), std::make_pair(std::string("a"), "A"),
        std::make_pair(std::string("n"), "A"));
    ASSERT_TRUE(result->isSuccess());
    ASSERT_STREQ("1\n", result->getNext()->toString().c_str());
}

TEST_F(ApiTest, ParamTypeError) {
    auto preparedStatement =
        conn->prepare("MATCH (a:person) WHERE a.fName STARTS WITH $n RETURN COUNT(*)");
    auto result =
        conn->execute(preparedStatement.get(), std::make_pair(std::string("n"), (int64_t)36));
    ASSERT_TRUE(result->hasNext());
    checkTuple(result->getNext().get(), "0\n");
}

TEST_F(ApiTest, MultipleExecutionOfPreparedStatement) {
    auto preparedStatement =
        conn->prepare("MATCH (a:person) WHERE a.fName STARTS WITH $n RETURN a.ID, a.fName");
    auto result = conn->execute(preparedStatement.get(), std::make_pair(std::string("n"), "A"));
    auto groundTruth = std::vector<std::string>{"0|Alice"};
    ASSERT_EQ(groundTruth, TestHelper::convertResultToString(*result));
    result = conn->execute(preparedStatement.get(), std::make_pair(std::string("n"), "B"));
    groundTruth = std::vector<std::string>{"2|Bob"};
    ASSERT_EQ(groundTruth, TestHelper::convertResultToString(*result));
}

static std::unique_ptr<Value> makeStructValue(std::vector<std::pair<std::string, Value>> fields) {
    std::vector<StructField> structFields;
    std::vector<std::unique_ptr<Value>> children;
    for (auto& [name, value] : fields) {
        structFields.emplace_back(name, value.getDataType().copy());
        children.push_back(value.copy());
    }
    return std::make_unique<Value>(LogicalType::STRUCT(std::move(structFields)),
        std::move(children));
}

static std::unordered_map<std::string, std::unique_ptr<Value>> makeParams(std::string name,
    std::unique_ptr<Value> value) {
    std::unordered_map<std::string, std::unique_ptr<Value>> params;
    params[std::move(name)] = std::move(value);
    return params;
}

// A cached plan reads a STRUCT parameter's fields by position, so it serves only parameters whose
// fields have the names it was bound with.
TEST_F(ApiTest, RepeatedExecuteStructParameterWithOtherFieldNames) {
    auto structOf = [](std::string name, int64_t value) {
        return makeStructValue({{std::move(name), Value(value)}});
    };
    auto stmt = conn->prepare("RETURN $p.a");
    ASSERT_TRUE(stmt->isSuccess()) << stmt->getErrorMessage();
    auto run = [&](std::unique_ptr<Value> value) {
        auto result = conn->executeWithParams(stmt.get(), makeParams("p", std::move(value)));
        return result->isSuccess() ? result->getNext()->toString() : result->getErrorMessage();
    };
    ASSERT_EQ(run(structOf("a", 1)), "1\n");
    ASSERT_EQ(run(structOf("a", 2)), "2\n");
    // The failed execution leaves no plan to reuse: repeating it fails again.
    for (auto attempt = 0u; attempt < 2; attempt++) {
        ASSERT_EQ(run(structOf("b", 3)), "Binder exception: Invalid struct field name: a.");
    }
    ASSERT_EQ(run(structOf("a", 4)), "4\n");

    // Field names of a struct inside a struct.
    auto nestedOf = [&](std::string name) {
        auto inner = structOf(std::move(name), 6);
        return makeStructValue({{"s", *inner}});
    };
    stmt = conn->prepare("RETURN $p.s.a");
    ASSERT_TRUE(stmt->isSuccess()) << stmt->getErrorMessage();
    ASSERT_EQ(run(nestedOf("a")), "6\n");
    ASSERT_EQ(run(nestedOf("b")), "Binder exception: Invalid struct field name: a.");

    // The same inside a list, and with the statement prepared with a value.
    auto listOf = [&](std::string name) {
        std::vector<std::unique_ptr<Value>> rows;
        rows.push_back(structOf(name, 5));
        auto type = LogicalType::LIST(rows[0]->getDataType().copy());
        return std::make_unique<Value>(std::move(type), std::move(rows));
    };
    stmt = conn->prepareWithParams("UNWIND $p AS row RETURN row.a", makeParams("p", listOf("a")));
    ASSERT_TRUE(stmt->isSuccess()) << stmt->getErrorMessage();
    ASSERT_EQ(run(listOf("a")), "5\n");
    ASSERT_EQ(run(listOf("b")), "Binder exception: Invalid struct field name: a.");
    ASSERT_EQ(run(listOf("a")), "5\n");

    // A write must not store one field's value in the property of another.
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE Doc(filename STRING PRIMARY KEY, title STRING, note STRING)")
            ->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:Doc {filename: 'a'})")->isSuccess());
    stmt = conn->prepare("MATCH (n:Doc) SET n.title = $p.title");
    ASSERT_TRUE(stmt->isSuccess()) << stmt->getErrorMessage();
    auto stringStructOf = [](std::string name, std::string value) {
        return makeStructValue({{std::move(name), Value(LogicalType::STRING(), std::move(value))}});
    };
    ASSERT_TRUE(conn->executeWithParams(stmt.get(), makeParams("p", stringStructOf("title", "t")))
                    ->isSuccess());
    auto result = conn->executeWithParams(stmt.get(), makeParams("p", stringStructOf("note", "n")));
    ASSERT_FALSE(result->isSuccess());
    ASSERT_EQ(result->getErrorMessage(), "Binder exception: Invalid struct field name: title.");
    ASSERT_EQ(std::vector<std::string>{"t|"},
        TestHelper::convertResultToString(*conn->query("MATCH (n:Doc) RETURN n.title, n.note")));
}

// A parameter of another type binds the statement again. When that fails, the plan bound for the
// earlier type must not serve a repeat of the failed execution.
TEST_F(ApiTest, RepeatedExecuteAfterFailedRebind) {
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE Doc(filename STRING PRIMARY KEY, count INT32, note STRING)")
            ->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:Doc {filename: 'a'})")->isSuccess());
    auto stmt = conn->prepare("MATCH (n:Doc) SET n.count = $c");
    ASSERT_TRUE(stmt->isSuccess()) << stmt->getErrorMessage();
    ASSERT_TRUE(
        conn->executeWithParams(stmt.get(), makeParams("c", std::make_unique<Value>((int64_t)5)))
            ->isSuccess());
    for (auto attempt = 0u; attempt < 2; attempt++) {
        auto result = conn->executeWithParams(stmt.get(),
            makeParams("c", std::make_unique<Value>(LogicalType::STRING(), std::string("str"))));
        ASSERT_FALSE(result->isSuccess()) << "attempt " << attempt;
        ASSERT_EQ(result->getErrorMessage(),
            "Binder exception: Expression $c has data type STRING but expected INT32. Implicit "
            "cast is not supported.");
    }
    ASSERT_EQ(std::vector<std::string>{"5"},
        TestHelper::convertResultToString(*conn->query("MATCH (n:Doc) RETURN n.count")));
    ASSERT_TRUE(
        conn->executeWithParams(stmt.get(), makeParams("c", std::make_unique<Value>((int64_t)7)))
            ->isSuccess());
    ASSERT_EQ(std::vector<std::string>{"7"},
        TestHelper::convertResultToString(*conn->query("MATCH (n:Doc) RETURN n.count")));

    // An execution that fails on a missing parameter has already stored the others.
    stmt = conn->prepare("MATCH (n:Doc) SET n.count = $c, n.note = $t");
    ASSERT_TRUE(stmt->isSuccess()) << stmt->getErrorMessage();
    auto strValue = [] {
        return std::make_unique<Value>(LogicalType::STRING(), std::string("str"));
    };
    auto bothParams = [&](std::unique_ptr<Value> c) {
        auto params = makeParams("c", std::move(c));
        params["t"] = strValue();
        return params;
    };
    ASSERT_TRUE(conn->executeWithParams(stmt.get(), bothParams(std::make_unique<Value>((int64_t)8)))
                    ->isSuccess());
    auto result = conn->executeWithParams(stmt.get(), makeParams("c", strValue()));
    ASSERT_FALSE(result->isSuccess());
    ASSERT_EQ(result->getErrorMessage(), "Parameter t not found.");
    result = conn->executeWithParams(stmt.get(), bothParams(strValue()));
    ASSERT_FALSE(result->isSuccess());
    ASSERT_EQ(result->getErrorMessage(),
        "Binder exception: Expression $c has data type STRING but expected INT32. Implicit cast "
        "is not supported.");
    ASSERT_EQ(std::vector<std::string>{"8"},
        TestHelper::convertResultToString(*conn->query("MATCH (n:Doc) RETURN n.count")));
}

TEST_F(ApiTest, SetParameterStructWithOtherFieldNames) {
    auto stmt = conn->prepareWithParams("RETURN $p.a",
        makeParams("p", makeStructValue({{"a", Value((int64_t)1)}})));
    ASSERT_TRUE(stmt->isSuccess()) << stmt->getErrorMessage();
    stmt->setParameter("p", *makeStructValue({{"a", Value((int64_t)2)}}));
    EXPECT_THROW(stmt->setParameter("p", *makeStructValue({{"b", Value((int64_t)3)}})),
        lbug::common::Exception);
}

TEST_F(ApiTest, RepeatedExecutePreparedSetseedReseeds) {
    auto seed = conn->prepare("RETURN setseed(0.2)");
    ASSERT_TRUE(seed->isSuccess()) << seed->getErrorMessage();
    std::vector<std::string> values;
    for (auto i = 0; i < 2; ++i) {
        ASSERT_TRUE(conn->execute(seed.get())->isSuccess());
        auto result = conn->query("RETURN random()");
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        values.push_back(TestHelper::convertResultToString(*result)[0]);
    }
    ASSERT_EQ(values[0], values[1]);
    ASSERT_TRUE(conn->query("RETURN setseed(0.2)")->isSuccess());
    auto unprepared = conn->query("RETURN random()");
    ASSERT_EQ(values[0], TestHelper::convertResultToString(*unprepared)[0]);
}

TEST_F(ApiTest, issueTest4) {
    auto preparedStatement = conn->prepare("RETURN CAST($1, 'STRING')");
    auto result = conn->execute(preparedStatement.get(),
        std::make_pair(std::string("1"), int128_t((int32_t)-123456789)));
    ASSERT_TRUE(result->hasNext());
    checkTuple(result->getNext().get(), "-123456789\n");
    ASSERT_FALSE(result->hasNext());
}

TEST_F(ApiTest, PrepareExport) {
    if (databasePath == "" || databasePath == ":memory:") {
        return;
    }
    // The tinysnb fixture contains INT128 columns and microsecond-precision INTERVAL values,
    // which EXPORT DATABASE (parquet) loudly rejects (#1176). Drop them so the prepared
    // export exercises the success path.
    for (const auto& query : std::vector<std::string>{"DROP TABLE movies", "DROP TABLE studyAt",
             "ALTER TABLE person DROP lastJobDuration", "ALTER TABLE organisation DROP history",
             "ALTER TABLE organisation DROP licenseValidInterval",
             "ALTER TABLE knows DROP validInterval"}) {
        ASSERT_TRUE(conn->query(query)->isSuccess());
    }
    auto newDBPath = TestHelper::getTempDir("export_db") + "/newdb";
    auto preparedStatement = conn->prepare("EXPORT DATABASE '" + newDBPath + '\'');
    auto result = conn->execute(preparedStatement.get());
    ASSERT_TRUE(result->isSuccess());
}

TEST_F(ApiTest, ParameterWith) {
    auto preparedStatement = conn->prepare("WITH $1 AS x RETURN x");
    ASSERT_TRUE(preparedStatement->isSuccess());
    auto result = conn->execute(preparedStatement.get(),
        std::make_pair(std::string("1"), std::string("abc")));
    auto groupTruth = std::vector<std::string>{"abc"};
    ASSERT_EQ(groupTruth, TestHelper::convertResultToString(*result));
}

// Regression tests for re-executing prepared statements whose physical plan is cached.
// The cached-plan fast path used to consume per-execution shared state on the first run,
// so the second and later executions returned empty results for primary-key/index scans
// and stale/truncated results once aggregates were involved.
static void createItemTableWithArtIndex(lbug::main::Connection* conn) {
    ASSERT_TRUE(conn->query("CALL enable_default_hash_index=false")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE Item(id INT64, name STRING, price DOUBLE, PRIMARY KEY(id))")
            ->isSuccess());
    ASSERT_TRUE(conn->query("CREATE ART INDEX item_id_idx FOR (a:Item) ON (a.id)")->isSuccess());
}

TEST_F(ApiTest, RepeatedExecutePreparedStatementPrimaryKeyScan) {
    createItemTableWithArtIndex(conn.get());
    ASSERT_TRUE(conn->query("CREATE (:Item {id: 50000, name: 'x'})")->isSuccess());

    auto preparedStatement = conn->prepare("MATCH (i:Item) WHERE i.id = 50000 RETURN i.name");
    ASSERT_TRUE(preparedStatement->isSuccess());
    auto groundTruth = std::vector<std::string>{"x"};
    for (auto run = 0u; run < 5; run++) {
        auto result = conn->execute(preparedStatement.get());
        ASSERT_TRUE(result->isSuccess()) << "run " << run;
        ASSERT_EQ(groundTruth,
            TestHelper::convertResultToString(*result, true /* checkOutputOrder */))
            << "run " << run;
    }
}

TEST_F(ApiTest, RepeatedExecutePreparedStatementPrimaryKeyScanWithParams) {
    createItemTableWithArtIndex(conn.get());
    ASSERT_TRUE(conn->query("CREATE (:Item {id: 50000, name: 'x'})")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:Item {id: 1, name: 'y'})")->isSuccess());

    auto preparedStatement = conn->prepare("MATCH (i:Item) WHERE i.id = $id RETURN i.name");
    ASSERT_TRUE(preparedStatement->isSuccess());
    struct ParamCase {
        int64_t id;
        std::vector<std::string> groundTruth;
    };
    const std::vector<ParamCase> cases = {{50000, {"x"}}, {1, {"y"}}, {50000, {"x"}},
        // A key that is not in the index must return an empty result, also on repeats.
        {9999, {}}};
    for (auto run = 0u; run < cases.size(); run++) {
        const auto& paramCase = cases[run];
        auto result =
            conn->execute(preparedStatement.get(), std::make_pair(std::string("id"), paramCase.id));
        ASSERT_TRUE(result->isSuccess()) << "run " << run;
        ASSERT_EQ(paramCase.groundTruth, TestHelper::convertResultToString(*result))
            << "run " << run;
    }
}

TEST_F(ApiTest, RepeatedExecutePreparedStatementAggregateOverIndexScan) {
    createItemTableWithArtIndex(conn.get());
    ASSERT_TRUE(conn->query("CREATE (:Item {id: 1, name: 'a', price: 1.0})")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:Item {id: 2, name: 'b', price: 2.0})")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:Item {id: 3, name: 'c', price: 3.0})")->isSuccess());

    auto countPS = conn->prepare("MATCH (i:Item) WHERE i.id >= 1 AND i.id <= 3 RETURN COUNT(*)");
    ASSERT_TRUE(countPS->isSuccess());
    auto rangePS = conn->prepare("MATCH (i:Item) WHERE i.id >= 2 AND i.id <= 1000 RETURN i.id");
    ASSERT_TRUE(rangePS->isSuccess());
    auto countGroundTruth = std::vector<std::string>{"3"};
    auto rangeGroundTruth = std::vector<std::string>{"2", "3"};
    for (auto run = 0u; run < 5; run++) {
        auto result = conn->execute(countPS.get());
        ASSERT_TRUE(result->isSuccess()) << "run " << run;
        ASSERT_EQ(countGroundTruth, TestHelper::convertResultToString(*result)) << "run " << run;

        result = conn->execute(rangePS.get());
        ASSERT_TRUE(result->isSuccess()) << "run " << run;
        ASSERT_EQ(rangeGroundTruth,
            TestHelper::convertResultToString(*result, true /* checkOutputOrder */))
            << "run " << run;
    }
}

TEST_F(ApiTest, RepeatedExecutePreparedStatementGroupByDistinctOrderBy) {
    createItemTableWithArtIndex(conn.get());
    ASSERT_TRUE(conn->query("CREATE (:Item {id: 1, name: 'a', price: 1.0})")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:Item {id: 2, name: 'b', price: 2.0})")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:Item {id: 3, name: 'a', price: 3.0})")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:Item {id: 4, name: 'b', price: 4.0})")->isSuccess());

    auto groupByPS = conn->prepare("MATCH (i:Item) RETURN i.name, COUNT(*) AS c ORDER BY i.name");
    ASSERT_TRUE(groupByPS->isSuccess());
    auto distinctPS = conn->prepare("MATCH (i:Item) RETURN DISTINCT i.name ORDER BY i.name");
    ASSERT_TRUE(distinctPS->isSuccess());
    auto orderByLimitPS = conn->prepare("MATCH (i:Item) RETURN i.id ORDER BY i.id DESC LIMIT 3");
    ASSERT_TRUE(orderByLimitPS->isSuccess());

    auto groupByGroundTruth = std::vector<std::string>{"a|2", "b|2"};
    auto distinctGroundTruth = std::vector<std::string>{"a", "b"};
    auto orderByLimitGroundTruth = std::vector<std::string>{"4", "3", "2"};
    // Interleave different prepared statements to exercise descriptor reuse across plans.
    for (auto run = 0u; run < 5; run++) {
        auto result = conn->execute(groupByPS.get());
        ASSERT_TRUE(result->isSuccess()) << "run " << run;
        ASSERT_EQ(groupByGroundTruth,
            TestHelper::convertResultToString(*result, true /* checkOutputOrder */))
            << "run " << run;

        result = conn->execute(distinctPS.get());
        ASSERT_TRUE(result->isSuccess()) << "run " << run;
        ASSERT_EQ(distinctGroundTruth,
            TestHelper::convertResultToString(*result, true /* checkOutputOrder */))
            << "run " << run;

        result = conn->execute(orderByLimitPS.get());
        ASSERT_TRUE(result->isSuccess()) << "run " << run;
        ASSERT_EQ(orderByLimitGroundTruth,
            TestHelper::convertResultToString(*result, true /* checkOutputOrder */))
            << "run " << run;
    }
}

// Regression test for https://github.com/LadybugDB/ladybug/issues/849: closing/destroying a
// prepared statement must release its entry in CachedPreparedStatementManager (parsed
// statement, logical plan and cached physical plan). Before the fix every successful
// prepare() permanently registered the entry and memory grew with every prepare() call.
TEST_F(ApiTest, PreparedStatementCloseUnregistersCachedPlan) {
    auto& manager = conn->getClientContext()->getCachedPreparedStatementManager();
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE T849 (id INT64 PRIMARY KEY, name STRING)")->isSuccess());

    constexpr auto numCycles = 100;
    std::vector<std::string> names;
    names.reserve(numCycles);
    for (auto i = 0u; i < numCycles; i++) {
        auto preparedStatement = conn->prepare("MATCH (t:T849) WHERE t.id = $id RETURN t.name");
        ASSERT_TRUE(preparedStatement->isSuccess());
        const auto name = preparedStatement->getName();
        // The statement is registered while it is alive.
        ASSERT_TRUE(manager.containsStatement(name)) << "cycle " << i;
        auto result =
            conn->execute(preparedStatement.get(), std::make_pair(std::string("id"), (int64_t)i));
        ASSERT_TRUE(result->isSuccess()) << "cycle " << i;
        names.push_back(name);
        // Destroying the statement must unregister (free) its cached plan ...
        preparedStatement.reset();
        ASSERT_FALSE(manager.containsStatement(name)) << "cycle " << i;
    }
    // ... and none of the entries from earlier cycles may have accumulated.
    for (auto& name : names) {
        ASSERT_FALSE(manager.containsStatement(name));
    }

    // Statements that are prepared but never executed must be released as well.
    auto preparedStatement = conn->prepare("RETURN $1 + 1");
    ASSERT_TRUE(preparedStatement->isSuccess());
    const auto name = preparedStatement->getName();
    ASSERT_TRUE(manager.containsStatement(name));
    preparedStatement.reset();
    ASSERT_FALSE(manager.containsStatement(name));
    ASSERT_EQ(manager.getCachedStatement(name), nullptr);
}

TEST_F(ApiTest, ExecuteStatementPreparedOnAnotherConnection) {
    auto preparedStatement = conn->prepare("RETURN 1 AS x");
    ASSERT_TRUE(preparedStatement->isSuccess());
    auto otherConn = std::make_unique<Connection>(database.get());
    auto result = otherConn->execute(preparedStatement.get());
    ASSERT_FALSE(result->isSuccess());
    ASSERT_EQ(result->getErrorMessage(),
        "Cannot find prepared statement with name " + preparedStatement->getName() + ".");
}

TEST_F(ApiTest, FailedPrepareIsReleasedOnDestroy) {
    auto& manager = conn->getClientContext()->getCachedPreparedStatementManager();

    // Binder errors: the (mostly empty) cached statement is still registered, so destroying
    // the failed statement must unregister it.
    auto preparedStatement = conn->prepare("MATCH (n:NoSuchTable849) RETURN n");
    ASSERT_FALSE(preparedStatement->isSuccess());
    ASSERT_FALSE(preparedStatement->getName().empty());
    const auto name = preparedStatement->getName();
    preparedStatement.reset();
    ASSERT_FALSE(manager.containsStatement(name));

    // Parse errors return an unregistered error statement (empty name); destroying it must
    // not touch the manager at all.
    auto parseErrorStatement = conn->prepare("THIS IS NOT CYPHER");
    ASSERT_FALSE(parseErrorStatement->isSuccess());
    ASSERT_TRUE(parseErrorStatement->getName().empty());
    parseErrorStatement.reset();
}

// Exercise the thread-local ResultSet reuse path with variable-length data: with the cached
// plan (and cached ResultSet) reused across executions, string overflow buffers and null
// masks from a prior execution must not leak into later ones.
TEST_F(ApiTest, RepeatedExecutePreparedStatementVariableLengthResults) {
    createItemTableWithArtIndex(conn.get());
    // The long names force the use of out-of-line string overflow buffers.
    const std::string longNameA(120, 'a');
    const std::string longNameB(90, 'b');
    ASSERT_TRUE(conn->query("CREATE (:Item {id: 1, name: 'short', price: 1.0})")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE (:Item {id: 2, name: '" + longNameA + "', price: 2.5})")->isSuccess());
    // No price: exercises null-mask reset across executions.
    ASSERT_TRUE(conn->query("CREATE (:Item {id: 3, name: 'with_null_price'})")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:Item {id: 4, name: '" + longNameB + "'})")->isSuccess());

    auto preparedStatement =
        conn->prepare("MATCH (i:Item) WHERE i.id = $id RETURN i.name, i.price");
    ASSERT_TRUE(preparedStatement->isSuccess());

    struct ParamCase {
        int64_t id;
        std::vector<std::string> groundTruth;
    };
    const std::vector<ParamCase> cases = {{2, {longNameA + "|2.500000"}}, {1, {"short|1.000000"}},
        {3, {"with_null_price|"}}, {4, {longNameB + "|"}}, {2, {longNameA + "|2.500000"}},
        {1, {"short|1.000000"}}};
    for (auto run = 0u; run < cases.size(); run++) {
        const auto& paramCase = cases[run];
        auto result =
            conn->execute(preparedStatement.get(), std::make_pair(std::string("id"), paramCase.id));
        ASSERT_TRUE(result->isSuccess()) << "run " << run;
        ASSERT_EQ(paramCase.groundTruth, TestHelper::convertResultToString(*result))
            << "run " << run;
    }
}

// Regression test for https://github.com/LadybugDB/ladybug/issues/862: re-executing the
// prepared statement of the same parameterized write query string (which takes the cached
// physical-plan fast path once the statement was prepared WITH its parameters) crashed with
// SIGSEGV. The root ResultCollector of a write statement has an empty result schema, so its
// FactorizedTable never allocates block collections or an overflow buffer; clear() in
// prepareForReuse() dereferenced the null collection.
static std::unordered_map<std::string, std::unique_ptr<Value>> makeIdValueParams(int64_t id,
    std::string val) {
    std::unordered_map<std::string, std::unique_ptr<Value>> params;
    params["id"] = std::make_unique<Value>(id);
    params["val"] = std::make_unique<Value>(std::move(val));
    return params;
}

TEST_F(ApiTest, RepeatedExecuteCachedPlanParameterizedWrite) {
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE Log(id INT64, value STRING, PRIMARY KEY(id))")->isSuccess());

    // Parameterized CREATE, same statement executed repeatedly (fast path on every run but
    // the first).
    const std::string createQuery = "CREATE (:Log {id: $id, value: $val})";
    auto createStmt = conn->prepareWithParams(createQuery, makeIdValueParams(1, "a"));
    ASSERT_TRUE(createStmt->isSuccess());
    for (auto run = 0u; run < 3; run++) {
        auto result = conn->executeWithParams(createStmt.get(),
            makeIdValueParams(run + 1, "v" + std::to_string(run)));
        ASSERT_TRUE(result->isSuccess()) << "run " << run;
    }

    // Parameterized MATCH ... SET, same statement executed repeatedly.
    const std::string setQuery = "MATCH (l:Log) WHERE l.id = $id SET l.value = $val";
    auto setStmt = conn->prepareWithParams(setQuery, makeIdValueParams(1, "x"));
    ASSERT_TRUE(setStmt->isSuccess());
    for (auto run = 0u; run < 2; run++) {
        auto result = conn->executeWithParams(setStmt.get(),
            makeIdValueParams(run + 1, "x" + std::to_string(run)));
        ASSERT_TRUE(result->isSuccess()) << "run " << run;
    }

    // Same string writes inside an explicit transaction.
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION")->isSuccess());
    auto txStmt = conn->prepareWithParams(createQuery, makeIdValueParams(10, "t1"));
    ASSERT_TRUE(txStmt->isSuccess());
    for (auto run = 0u; run < 2; run++) {
        auto result = conn->executeWithParams(txStmt.get(),
            makeIdValueParams(10 + run, "t" + std::to_string(run)));
        ASSERT_TRUE(result->isSuccess()) << "run " << run;
    }
    ASSERT_TRUE(conn->query("COMMIT")->isSuccess());

    ASSERT_EQ(std::vector<std::string>{"5"},
        TestHelper::convertResultToString(*conn->query("MATCH (l:Log) RETURN COUNT(l)")));
}

TEST_F(ApiTest, RepeatedExecuteCachedPlanParameterizedRead) {
    createItemTableWithArtIndex(conn.get());
    ASSERT_TRUE(conn->query("CREATE (:Item {id: 1, name: 'a', price: 1.0})")->isSuccess());

    // Reads through the fast path must keep working too (they were unaffected by #862, but
    // guard the empty-schema fix against regressing the non-empty-schema case).
    auto readStmt = conn->prepareWithParams("MATCH (i:Item) WHERE i.id = $id RETURN i.name",
        makeIdValueParams(1, "a"));
    ASSERT_TRUE(readStmt->isSuccess());
    for (auto run = 0u; run < 3; run++) {
        auto result = conn->executeWithParams(readStmt.get(), makeIdValueParams(1, "a"));
        ASSERT_TRUE(result->isSuccess()) << "run " << run;
        ASSERT_EQ(std::vector<std::string>{"a"}, TestHelper::convertResultToString(*result))
            << "run " << run;
    }
}

// Regression test for issue #877: re-executing the same parameterized query string (the
// recommended form, which reuses the cached physical plan) returned the first execution's
// rows whenever the plan contained a sort, top-k, join, OPTIONAL MATCH, UNION, subquery or
// a LIMIT/SKIP counter. Root causes: operator copy() dropped sub-pipelines from the cached
// plan tree, and shared states kept per-execution state across executions.
TEST_F(ApiTest, RepeatedParameterizedCachedPlanExecution877) {
    ASSERT_TRUE(conn->query("CREATE NODE TABLE N(id INT64, PRIMARY KEY(id));")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE M(id INT64, PRIMARY KEY(id));")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE REL TABLE E(FROM N TO M);")->isSuccess());
    for (auto i = 1; i <= 3; ++i) {
        auto id = std::to_string(i);
        ASSERT_TRUE(conn->query("CREATE (:N {id: " + id + "});")->isSuccess());
        ASSERT_TRUE(conn->query("CREATE (:M {id: " + id + "});")->isSuccess());
        ASSERT_TRUE(conn->query("MATCH (a:N {id: " + id + "}), (b:M {id: " + id +
                                "}) CREATE (a)-[:E]->(b);")
                        ->isSuccess());
    }

    // Mirrors the recommended Python usage: execute(query, params) prepares the query string
    // and executes it with parameters each time, taking the cached-physical-plan fast path
    // from the second execution on.
    // Mirrors the recommended Python usage: execute(query, params) implicitly prepares the
    // query WITH typed parameters once, then re-executes the same prepared statement with
    // different parameter values, taking the cached-physical-plan fast path from the second
    // execution on.
    auto prepareAndExecute = [&](const std::string& query, int64_t v) {
        static std::unordered_map<std::string, std::unique_ptr<PreparedStatement>> cache;
        auto it = cache.find(query);
        if (it == cache.end()) {
            std::unordered_map<std::string, std::unique_ptr<Value>> prepareParams;
            prepareParams["v"] = std::make_unique<Value>(v);
            auto prepared = conn->prepareWithParams(query, std::move(prepareParams));
            EXPECT_TRUE(prepared->isSuccess()) << query;
            it = cache.emplace(query, std::move(prepared)).first;
        }
        std::unordered_map<std::string, std::unique_ptr<Value>> params;
        params["v"] = std::make_unique<Value>(v);
        return conn->executeWithParams(it->second.get(), std::move(params));
    };

    // {query, expected result rows for v = 1, 2, 3}
    const std::vector<std::tuple<std::string, std::vector<std::vector<std::string>>>> cases = {
        {"MATCH (n:N) WHERE n.id = $v RETURN count(n)", {{"1"}, {"1"}, {"1"}}},
        {"MATCH (n:N) WHERE n.id = $v RETURN n.id ORDER BY n.id", {{"1"}, {"2"}, {"3"}}},
        {"MATCH (n:N) WHERE n.id <= $v RETURN n.id ORDER BY n.id LIMIT 2",
            {{"1"}, {"1", "2"}, {"1", "2"}}},
        {"MATCH (n:N) WHERE n.id = $v RETURN n.id ORDER BY n.id LIMIT 1", {{"1"}, {"2"}, {"3"}}},
        {"MATCH (a:N)-[:E]->(b:M) WHERE a.id = $v RETURN b.id", {{"1"}, {"2"}, {"3"}}},
        {"MATCH (a:N), (b:M) WHERE a.id = $v AND b.id = $v RETURN b.id", {{"1"}, {"2"}, {"3"}}},
        {"MATCH (n:N) WHERE n.id = $v OPTIONAL MATCH (n)-[:E]->(m) RETURN n.id",
            {{"1"}, {"2"}, {"3"}}},
        {"MATCH (n:N) WHERE n.id = $v RETURN n.id UNION ALL MATCH (m:M) WHERE m.id = $v "
         "RETURN m.id",
            {{"1", "1"}, {"2", "2"}, {"3", "3"}}},
        {"MATCH (n:N) WHERE n.id = $v AND EXISTS { MATCH (n)-[:E]->(m) } RETURN n.id",
            {{"1"}, {"2"}, {"3"}}},
        {"MATCH (a:N)-[:E*1..2]->(b:M) WHERE a.id = $v RETURN b.id", {{"1"}, {"2"}, {"3"}}},
    };
    for (auto& [query, expectedPerV] : cases) {
        for (auto v = 1; v <= 3; ++v) {
            // First execution populates the plan cache; the rest exercise the fast path.
            prepareAndExecute(query, v);
            auto result = prepareAndExecute(query, v);
            ASSERT_TRUE(result->isSuccess()) << query;
            ASSERT_EQ(expectedPerV[v - 1], TestHelper::convertResultToString(*result))
                << query << " with v=" << v;
        }
    }
}

// Returns true iff the cached physical plan of the prepared statement named `ps.getName()`
// has been populated (i.e. the statement is allowed to take the cached-plan fast path).
static bool cachedPlanExists(Connection* conn, const PreparedStatement& ps);

// Regression test for issue #906 (LDBC query 11 shape): re-executing a DISTINCT aggregate
// through the cached-physical-plan fast path segfaulted in FactorizedTableSchema::copy.
// Root cause: HashTableQueue::mergeInto() consumes a queue (nulling its headBlock), and
// HashAggregateSharedState::resetForReuse() rebuilt the per-function distinct queues via
// distinctQueue->copy(), dereferencing the nulled headBlock.
TEST_F(ApiTest, RepeatedDistinctAggregateCachedPlanExecution906) {
    // LDBC query 11 shape against the tinysnb graph loaded by the fixture: traversal join,
    // DISTINCT hash aggregate grouped by key, ORDER BY plus LIMIT.
    const std::string query = "MATCH (p:person)-[:workAt]->(o:organisation) WHERE o.ID > 0 "
                              "RETURN COUNT(DISTINCT p.ID) AS num_e, o.name "
                              "ORDER BY num_e DESC LIMIT 1;";
    std::unordered_map<std::string, std::unique_ptr<Value>> noParams;
    auto prepared = conn->prepareWithParams(query, std::move(noParams));
    ASSERT_TRUE(prepared->isSuccess()) << prepared->getErrorMessage();
    // First execution populates the plan cache; the second takes the fast path that crashed.
    std::vector<std::string> first;
    for (auto run = 0; run < 3; run++) {
        std::unordered_map<std::string, std::unique_ptr<Value>> params;
        auto result = conn->executeWithParams(prepared.get(), std::move(params));
        ASSERT_TRUE(result->isSuccess()) << "run " << run;
        auto rows = TestHelper::convertResultToString(*result);
        ASSERT_FALSE(rows.empty()) << "run " << run;
        if (run == 0) {
            first = rows;
        } else {
            ASSERT_EQ(first, rows) << "run " << run;
        }
    }
    ASSERT_TRUE(cachedPlanExists(conn.get(), *prepared));
}

// Aggregates have one partition per configured thread, here 8. Partitions other than the first get
// a hash table only when they receive tuples, and a cached plan drops those tables before it runs
// again. The groups change between executions, so partitions go from full to empty and back. Each
// group also runs alone: whichever partition it hashes to, readers pass partitions without a table
// on the way to it.
TEST_F(ApiTest, RepeatedAggregateCachedPlanWithChangingGroupCount) {
    conn->setMaxNumThreadForExec(8);
    ASSERT_TRUE(conn->query("CREATE NODE TABLE T(id INT64, g INT64, v INT64, PRIMARY KEY(id))")
                    ->isSuccess());
    // Several morsels, so that more than one thread appends to the same partition queues.
    ASSERT_TRUE(conn->query("UNWIND range(0, 9999) AS i CREATE (:T {id: i, g: i % 100, v: i % 7})")
                    ->isSuccess());
    auto groupBy = conn->prepare("MATCH (t:T) WHERE t.id >= $lo AND t.id < $hi "
                                 "RETURN t.g, count(*), count(DISTINCT t.v) ORDER BY t.g");
    ASSERT_TRUE(groupBy->isSuccess()) << groupBy->getErrorMessage();
    auto distinct =
        conn->prepare("MATCH (t:T) WHERE t.id >= $lo AND t.id < $hi RETURN count(DISTINCT t.g)");
    ASSERT_TRUE(distinct->isSuccess()) << distinct->getErrorMessage();
    auto distinctLimit =
        conn->prepare("MATCH (t:T) WHERE t.id >= $lo AND t.id < $hi RETURN DISTINCT t.g LIMIT 5");
    ASSERT_TRUE(distinctLimit->isSuccess()) << distinctLimit->getErrorMessage();
    std::vector<std::pair<int64_t, int64_t>> ranges = {{0, 10000}, {0, 0}, {0, 7}};
    for (int64_t g = 0; g < 100; g++) {
        ranges.emplace_back(g, g + 1);
    }
    ranges.emplace_back(0, 10000);
    for (const auto& [lo, hi] : ranges) {
        std::map<int64_t, std::pair<int64_t, std::set<int64_t>>> groups;
        for (auto id = lo; id < hi; id++) {
            auto& [count, values] = groups[id % 100];
            count++;
            values.insert(id % 7);
        }
        std::vector<std::string> groupByGroundTruth;
        for (const auto& [g, group] : groups) {
            groupByGroundTruth.push_back(std::to_string(g) + "|" + std::to_string(group.first) +
                                         "|" + std::to_string(group.second.size()));
        }
        const auto lower = std::make_pair(std::string("lo"), lo);
        const auto upper = std::make_pair(std::string("hi"), hi);
        auto result = conn->execute(groupBy.get(), lower, upper);
        ASSERT_TRUE(result->isSuccess()) << lo << ".." << hi << ": " << result->getErrorMessage();
        ASSERT_EQ(groupByGroundTruth,
            TestHelper::convertResultToString(*result, true /* checkOutputOrder */))
            << lo << ".." << hi;
        result = conn->execute(distinct.get(), lower, upper);
        ASSERT_TRUE(result->isSuccess()) << lo << ".." << hi << ": " << result->getErrorMessage();
        ASSERT_EQ(std::vector<std::string>{std::to_string(groups.size())},
            TestHelper::convertResultToString(*result))
            << lo << ".." << hi;
        result = conn->execute(distinctLimit.get(), lower, upper);
        ASSERT_TRUE(result->isSuccess()) << lo << ".." << hi << ": " << result->getErrorMessage();
        const auto rows = TestHelper::convertResultToString(*result);
        ASSERT_EQ(std::min<size_t>(groups.size(), 5), rows.size()) << lo << ".." << hi;
        for (const auto& row : rows) {
            ASSERT_TRUE(groups.contains(std::stoll(row))) << lo << ".." << hi << ": " << row;
        }
    }
    ASSERT_TRUE(cachedPlanExists(conn.get(), *groupBy));
    ASSERT_TRUE(cachedPlanExists(conn.get(), *distinct));
    ASSERT_TRUE(cachedPlanExists(conn.get(), *distinctLimit));
}

// An execution that fails after the aggregate flushed tuples into its partition queues must not
// leave them to the next execution. With 100,000 keys, the thread-local tables fill up and flush
// into the queues before the cast fails on the last row.
TEST_F(ApiTest, RepeatedAggregateCachedPlanAfterFailedExecution) {
    ASSERT_TRUE(conn->query("CREATE NODE TABLE U(id INT64, PRIMARY KEY(id))")->isSuccess());
    ASSERT_TRUE(conn->query("UNWIND range(0, 99999) AS i CREATE (:U {id: i})")->isSuccess());
    // id + $z, except on the row whose id is $z, where the cast fails.
    const std::string key = "t.id + $z + CAST(CASE WHEN t.id = $z THEN 'x' ELSE '0' END AS INT64)";
    // One partition, then 8.
    for (const uint64_t threads : {1u, 8u}) {
        conn->setMaxNumThreadForExec(threads);
        auto groupBy = conn->prepare(
            "MATCH (t:U) WITH " + key + " AS k, count(*) AS c RETURN count(*), max(c)");
        ASSERT_TRUE(groupBy->isSuccess()) << groupBy->getErrorMessage();
        auto distinct = conn->prepare("MATCH (t:U) RETURN count(DISTINCT " + key + ")");
        ASSERT_TRUE(distinct->isSuccess()) << distinct->getErrorMessage();
        const std::vector<std::pair<PreparedStatement*, std::string>> cases = {
            {groupBy.get(), "100000|1"}, {distinct.get(), "100000"}};
        for (auto run = 0; run < 2; run++) {
            for (const auto& [preparedStatement, groundTruth] : cases) {
                auto result = conn->execute(preparedStatement,
                    std::make_pair(std::string("z"), static_cast<int64_t>(99999)));
                ASSERT_FALSE(result->isSuccess()) << threads << " threads, run " << run;
                ASSERT_NE(result->getErrorMessage().find("Cast failed"), std::string::npos)
                    << result->getErrorMessage();
                // Keys are now id - 1, none of them equal to a key of the failed execution.
                result = conn->execute(preparedStatement,
                    std::make_pair(std::string("z"), static_cast<int64_t>(-1)));
                ASSERT_TRUE(result->isSuccess())
                    << threads << " threads, run " << run << ": " << result->getErrorMessage();
                ASSERT_EQ(std::vector<std::string>{groundTruth},
                    TestHelper::convertResultToString(*result))
                    << threads << " threads, run " << run;
            }
        }
        ASSERT_TRUE(cachedPlanExists(conn.get(), *groupBy));
        ASSERT_TRUE(cachedPlanExists(conn.get(), *distinct));
    }
}

// Regression test for issue #1030: re-running a cached parameterized rel scan after a
// committed transaction that inserted a node segfaulted in NodeTable::initScanState.
// Root cause: ScanNodeTableSharedState is shared across cached physical plan clones, but
// initialize() never reset numUnCommittedNodeGroups. After the in-transaction execution
// saw the new node's local group, a later read execution was handed an UNCOMMITTED morsel
// whose local table was gone with the committed transaction, dereferencing null (+0x68).
TEST_F(ApiTest, RepeatedScanAfterNodeInsertCachedPlanExecution1030) {
    ASSERT_TRUE(conn->query("CREATE NODE TABLE N(id STRING, PRIMARY KEY(id))")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE REL TABLE R(FROM N TO N, tag STRING)")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:N {id: 'a'}), (:N {id: 'b'})")->isSuccess());
    ASSERT_TRUE(
        conn->query("MATCH (a:N {id: 'a'}), (b:N {id: 'b'}) CREATE (a)-[:R {tag: 't'}]->(b)")
            ->isSuccess());
    const std::string scan = "MATCH ()-[r:R]->() WHERE r.tag = $tag RETURN count(r)";
    std::unordered_map<std::string, std::unique_ptr<Value>> prepareParams;
    prepareParams["tag"] = std::make_unique<Value>(std::string("x"));
    auto prepared = conn->prepareWithParams(scan, std::move(prepareParams));
    ASSERT_TRUE(prepared->isSuccess()) << prepared->getErrorMessage();
    auto executeWithTag = [&](const std::string& tag) {
        std::unordered_map<std::string, std::unique_ptr<Value>> params;
        params["tag"] = std::make_unique<Value>(tag);
        return conn->executeWithParams(prepared.get(), std::move(params));
    };
    // Execute inside an explicit write transaction that inserts a node, populating the
    // shared scan state (and the plan cache) with uncommitted morsels.
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:N {id: 'c'})")->isSuccess());
    auto inTxnResult = executeWithTag("x");
    ASSERT_TRUE(inTxnResult->isSuccess()) << inTxnResult->getErrorMessage();
    ASSERT_TRUE(conn->query("COMMIT")->isSuccess());
    ASSERT_TRUE(cachedPlanExists(conn.get(), *prepared));
    // Re-running the same cached plan after the commit must not touch the committed
    // transaction's local storage. Before the fix this segfaulted.
    for (auto run = 0; run < 3; run++) {
        auto result = executeWithTag("t");
        ASSERT_TRUE(result->isSuccess()) << "run " << run << ": " << result->getErrorMessage();
        ASSERT_EQ(std::vector<std::string>{"1"}, TestHelper::convertResultToString(*result))
            << "run " << run;
        result = executeWithTag("x");
        ASSERT_TRUE(result->isSuccess()) << "run " << run << ": " << result->getErrorMessage();
        ASSERT_EQ(std::vector<std::string>{"0"}, TestHelper::convertResultToString(*result))
            << "run " << run;
    }
    // The same shape as a write must also reuse the plan safely.
    const std::string deleteShape = "MATCH ()-[r:R]->() WHERE r.tag = $tag DELETE r";
    std::unordered_map<std::string, std::unique_ptr<Value>> deletePrepareParams;
    deletePrepareParams["tag"] = std::make_unique<Value>(std::string("t"));
    auto deletePrepared = conn->prepareWithParams(deleteShape, std::move(deletePrepareParams));
    ASSERT_TRUE(deletePrepared->isSuccess()) << deletePrepared->getErrorMessage();
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:N {id: 'd'})")->isSuccess());
    {
        std::unordered_map<std::string, std::unique_ptr<Value>> params;
        params["tag"] = std::make_unique<Value>(std::string("z"));
        auto inTxnDelete = conn->executeWithParams(deletePrepared.get(), std::move(params));
        ASSERT_TRUE(inTxnDelete->isSuccess()) << inTxnDelete->getErrorMessage();
    }
    ASSERT_TRUE(conn->query("COMMIT")->isSuccess());
    for (auto run = 0; run < 2; run++) {
        std::unordered_map<std::string, std::unique_ptr<Value>> params;
        params["tag"] = std::make_unique<Value>(std::string("z"));
        auto result = conn->executeWithParams(deletePrepared.get(), std::move(params));
        ASSERT_TRUE(result->isSuccess()) << "run " << run << ": " << result->getErrorMessage();
    }
    // The rel from the setup is untouched by the 'z' deletes.
    auto result = executeWithTag("t");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(std::vector<std::string>{"1"}, TestHelper::convertResultToString(*result));
}

static bool cachedPlanExists(Connection* conn, const PreparedStatement& ps) {
    const auto& manager = conn->getClientContext()->getCachedPreparedStatementManager();
    if (!manager.containsStatement(ps.getName())) {
        return false;
    }
    return manager.getCachedStatement(ps.getName())->physicalPlanCache != nullptr;
}

// A statement prepared without parameter values, as the C API prepares, is bound on its first
// execution. Later executions with the same parameter types reuse that plan.
TEST_F(ApiTest, PrepareWithoutParamsReusesPlan) {
    auto preparedStatement = conn->prepare("MATCH (a:person) WHERE a.ID = $id RETURN a.fName");
    ASSERT_TRUE(preparedStatement->isSuccess());
    auto execute = [&](auto id) {
        auto result = conn->execute(preparedStatement.get(), std::make_pair(std::string("id"), id));
        EXPECT_TRUE(result->isSuccess()) << result->getErrorMessage();
        return TestHelper::convertResultToString(*result);
    };
    const std::vector<std::string> alice{"Alice"}, bob{"Bob"}, carol{"Carol"};
    ASSERT_FALSE(cachedPlanExists(conn.get(), *preparedStatement));
    ASSERT_EQ(execute(int64_t{0}), alice);
    ASSERT_TRUE(cachedPlanExists(conn.get(), *preparedStatement));
    ASSERT_EQ(execute(int64_t{2}), bob);
    ASSERT_EQ(execute(int64_t{0}), alice);
    // A new parameter type rebinds, and the plan bound for it is the one reused next.
    ASSERT_EQ(execute(int32_t{3}), carol);
    ASSERT_TRUE(cachedPlanExists(conn.get(), *preparedStatement));
    ASSERT_EQ(execute(int32_t{3}), carol);
    ASSERT_EQ(execute(2.0), bob);
    ASSERT_EQ(execute(2.0), bob);
    ASSERT_EQ(execute(std::string("2")), bob);
    ASSERT_EQ(execute(std::string("2")), bob);
    ASSERT_EQ(execute(int64_t{2}), bob);
    ASSERT_EQ(execute(int64_t{2}), bob);
    auto missing = conn->executeWithParams(preparedStatement.get(), {});
    ASSERT_FALSE(missing->isSuccess());
    ASSERT_EQ(missing->getErrorMessage(), "Parameter id not found.");
}

// A statement prepared with values is rebound for a parameter of another type; the next
// execution with that type must reuse the rebound plan, not the one bound for the old type.
TEST_F(ApiTest, PrepareWithParamsTypeChangeReusesReboundPlan) {
    std::unordered_map<std::string, std::unique_ptr<Value>> params;
    params["id"] = std::make_unique<Value>(int64_t{0});
    auto preparedStatement = conn->prepareWithParams(
        "MATCH (a:person) WHERE a.ID = $id RETURN a.fName", std::move(params));
    ASSERT_TRUE(preparedStatement->isSuccess());
    auto execute = [&](auto id) {
        auto result = conn->execute(preparedStatement.get(), std::make_pair(std::string("id"), id));
        EXPECT_TRUE(result->isSuccess()) << result->getErrorMessage();
        return TestHelper::convertResultToString(*result);
    };
    ASSERT_EQ(execute(int64_t{0}), std::vector<std::string>{"Alice"});
    ASSERT_EQ(execute(int32_t{3}), std::vector<std::string>{"Carol"});
    ASSERT_EQ(execute(int32_t{3}), std::vector<std::string>{"Carol"});
}

// A parameter baked into the plan (here LIMIT) keeps a statement prepared without values off the
// cached-plan path.
TEST_F(ApiTest, PrepareWithoutParamsBakedLimitIsNotCached) {
    auto preparedStatement =
        conn->prepare("MATCH (a:person) RETURN a.fName ORDER BY a.fName LIMIT $n");
    ASSERT_TRUE(preparedStatement->isSuccess());
    for (auto n : {int64_t{1}, int64_t{2}, int64_t{1}}) {
        auto result = conn->execute(preparedStatement.get(), std::make_pair(std::string("n"), n));
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        ASSERT_EQ(TestHelper::convertResultToString(*result).size(), static_cast<size_t>(n));
        ASSERT_FALSE(cachedPlanExists(conn.get(), *preparedStatement));
    }
}

// Regression coverage for the `enable_cached_prepared_statement` setting: a kill switch for
// latent state-reuse bugs in the cached-physical-plan fast path (see issue #877 and friends).
TEST_F(ApiTest, EnableCachedPreparedStatementSetting) {
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE Log(id INT64, value STRING, PRIMARY KEY(id))")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:Log {id: 1, value: 'a'})")->isSuccess());
    const std::string readQuery = "MATCH (l:Log) WHERE l.id = $id RETURN l.value";
    const std::string writeQuery = "CREATE (:Log {id: $id, value: $val})";

    // The setting round-trips and rejects invalid values.
    ASSERT_TRUE(conn->query("CALL enable_cached_prepared_statement='reads';")->isSuccess());
    ASSERT_EQ(std::vector<std::string>{"READS"},
        TestHelper::convertResultToString(
            *conn->query("CALL current_setting('enable_cached_prepared_statement') RETURN *")));
    ASSERT_FALSE(conn->query("CALL enable_cached_prepared_statement='banana';")->isSuccess());
    // The default is BOTH: read and write statements both populate the plan cache.
    ASSERT_TRUE(conn->query("CALL enable_cached_prepared_statement='both';")->isSuccess());
    ASSERT_EQ(std::vector<std::string>{"BOTH"},
        TestHelper::convertResultToString(
            *conn->query("CALL current_setting('enable_cached_prepared_statement') RETURN *")));
    auto readStmt = conn->prepareWithParams(readQuery, makeIdValueParams(1, "a"));
    ASSERT_TRUE(readStmt->isSuccess());
    for (auto run = 0; run < 2; ++run) {
        auto result = conn->executeWithParams(readStmt.get(), makeIdValueParams(1, "a"));
        ASSERT_TRUE(result->isSuccess()) << "run " << run;
        ASSERT_EQ(std::vector<std::string>{"a"}, TestHelper::convertResultToString(*result))
            << "run " << run;
    }
    ASSERT_TRUE(cachedPlanExists(conn.get(), *readStmt));

    auto writeStmt = conn->prepareWithParams(writeQuery, makeIdValueParams(100, "w0"));
    ASSERT_TRUE(writeStmt->isSuccess());
    for (auto run = 0; run < 2; ++run) {
        auto result = conn->executeWithParams(writeStmt.get(),
            makeIdValueParams(100 + run, "w" + std::to_string(run)));
        ASSERT_TRUE(result->isSuccess()) << "run " << run;
    }
    ASSERT_TRUE(cachedPlanExists(conn.get(), *writeStmt));

    // READS: read plans are cached, write plans are not.
    ASSERT_TRUE(conn->query("CALL enable_cached_prepared_statement='reads';")->isSuccess());
    auto writeStmtReads = conn->prepareWithParams(writeQuery, makeIdValueParams(200, "r0"));
    ASSERT_TRUE(writeStmtReads->isSuccess());
    for (auto run = 0; run < 2; ++run) {
        auto result = conn->executeWithParams(writeStmtReads.get(),
            makeIdValueParams(200 + run, "r" + std::to_string(run)));
        ASSERT_TRUE(result->isSuccess()) << "run " << run;
    }
    ASSERT_FALSE(cachedPlanExists(conn.get(), *writeStmtReads));

    auto readStmtReads = conn->prepareWithParams(readQuery, makeIdValueParams(1, "a"));
    ASSERT_TRUE(readStmtReads->isSuccess());
    auto result = conn->executeWithParams(readStmtReads.get(), makeIdValueParams(1, "a"));
    ASSERT_TRUE(result->isSuccess());
    ASSERT_EQ(std::vector<std::string>{"a"}, TestHelper::convertResultToString(*result));
    ASSERT_TRUE(cachedPlanExists(conn.get(), *readStmtReads));

    // WRITES: write plans are cached, read plans are not.
    ASSERT_TRUE(conn->query("CALL enable_cached_prepared_statement='writes';")->isSuccess());
    auto readStmtWrites = conn->prepareWithParams(readQuery, makeIdValueParams(1, "a"));
    ASSERT_TRUE(readStmtWrites->isSuccess());
    result = conn->executeWithParams(readStmtWrites.get(), makeIdValueParams(1, "a"));
    ASSERT_TRUE(result->isSuccess());
    ASSERT_EQ(std::vector<std::string>{"a"}, TestHelper::convertResultToString(*result));
    ASSERT_FALSE(cachedPlanExists(conn.get(), *readStmtWrites));

    auto writeStmtWrites = conn->prepareWithParams(writeQuery, makeIdValueParams(300, "s0"));
    ASSERT_TRUE(writeStmtWrites->isSuccess());
    for (auto run = 0; run < 2; ++run) {
        result = conn->executeWithParams(writeStmtWrites.get(),
            makeIdValueParams(300 + run, "s" + std::to_string(run)));
        ASSERT_TRUE(result->isSuccess()) << "run " << run;
    }
    ASSERT_TRUE(cachedPlanExists(conn.get(), *writeStmtWrites));

    // NONE: no plan caching at all, but repeated executions still return correct results.
    ASSERT_TRUE(conn->query("CALL enable_cached_prepared_statement='none';")->isSuccess());
    auto readStmtNone = conn->prepareWithParams(readQuery, makeIdValueParams(1, "a"));
    ASSERT_TRUE(readStmtNone->isSuccess());
    for (auto run = 0; run < 3; ++run) {
        result = conn->executeWithParams(readStmtNone.get(), makeIdValueParams(1, "a"));
        ASSERT_TRUE(result->isSuccess()) << "run " << run;
        ASSERT_EQ(std::vector<std::string>{"a"}, TestHelper::convertResultToString(*result))
            << "run " << run;
    }
    ASSERT_FALSE(cachedPlanExists(conn.get(), *readStmtNone));

    // Restore the default.
    ASSERT_TRUE(conn->query("CALL enable_cached_prepared_statement='both';")->isSuccess());
}

static uint64_t countSemiMaskTargets(const lbug::planner::LogicalOperator& op) {
    uint64_t count = 0;
    if (op.getOperatorType() == lbug::planner::LogicalOperatorType::SEMI_MASKER) {
        count += op.constCast<lbug::planner::LogicalSemiMasker>().getTargetOperators().size();
    }
    for (auto i = 0u; i < op.getNumChildren(); i++) {
        count += countSemiMaskTargets(*op.getChild(i));
    }
    return count;
}

// A prepared statement whose physical plan is not kept maps its logical plan again on every
// execution. Mapping a recursive extend with a node predicate must not grow the plan.
TEST_F(ApiTest, RemappedPlanKeepsSemiMaskTargets) {
    ASSERT_TRUE(conn->query("CALL enable_cached_prepared_statement='none'")->isSuccess());
    auto prepared = conn->prepare("MATCH (a:person)-[:knows*1..2 (r, n | WHERE n.age > 20)]->"
                                  "(b:person) WHERE a.ID = 0 RETURN count(*)");
    ASSERT_TRUE(prepared->isSuccess()) << prepared->getErrorMessage();
    const auto& manager = conn->getClientContext()->getCachedPreparedStatementManager();
    const auto& plan = *manager.getCachedStatement(prepared->getName())->logicalPlan;
    std::vector<uint64_t> numTargets;
    for (auto run = 0; run < 3; run++) {
        auto result = conn->executeWithParams(prepared.get(), {});
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        EXPECT_EQ(TestHelper::convertResultToString(*result), std::vector<std::string>{"9"});
        numTargets.push_back(countSemiMaskTargets(*plan.getLastOperator()));
    }
    EXPECT_GT(numTargets[0], 0u);
    EXPECT_EQ(numTargets, std::vector<uint64_t>(3, numTargets[0]));
}

// A predicate built only from parameters reads nothing from the input, so it holds for every row
// or for none. It used to hold for every row regardless: the join-order planner claimed such a
// predicate for a query graph (its variable check passes vacuously for a variable-free predicate)
// but never emitted it, because the same emptiness makes the join-order search report it as
// already matched -- no FILTER was planned at all. The equivalent literal predicate is folded by
// the binder and so never reached that path, which is why only the parameterised form was affected.
TEST_F(ApiTest, ParameterOnlyPredicateFilters) {
    auto falsePredicate = conn->prepare("MATCH (a:person) WHERE $depth >= 2 RETURN a.ID;");
    ASSERT_TRUE(falsePredicate->isSuccess()) << falsePredicate->getErrorMessage();
    auto excluded =
        conn->execute(falsePredicate.get(), std::make_pair(std::string("depth"), (int64_t)1));
    ASSERT_TRUE(excluded->isSuccess()) << excluded->getErrorMessage();
    ASSERT_EQ(excluded->getNumTuples(), 0u);

    // The same statement with a value that satisfies the predicate must still return everything.
    auto included =
        conn->execute(falsePredicate.get(), std::make_pair(std::string("depth"), (int64_t)5));
    ASSERT_TRUE(included->isSuccess()) << included->getErrorMessage();
    ASSERT_EQ(included->getNumTuples(), 8u);

    // Mixed with a predicate that does read the input, in both conjunct orders.
    auto mixed = conn->prepare("MATCH (a:person) WHERE $depth >= 2 AND a.ID >= 0 RETURN a.ID;");
    ASSERT_TRUE(mixed->isSuccess()) << mixed->getErrorMessage();
    auto mixedResult = conn->execute(mixed.get(), std::make_pair(std::string("depth"), (int64_t)1));
    ASSERT_TRUE(mixedResult->isSuccess()) << mixedResult->getErrorMessage();
    ASSERT_EQ(mixedResult->getNumTuples(), 0u);

    auto mixedReversed =
        conn->prepare("MATCH (a:person) WHERE a.ID >= 0 AND $depth >= 2 RETURN a.ID;");
    ASSERT_TRUE(mixedReversed->isSuccess()) << mixedReversed->getErrorMessage();
    auto mixedReversedResult =
        conn->execute(mixedReversed.get(), std::make_pair(std::string("depth"), (int64_t)1));
    ASSERT_TRUE(mixedReversedResult->isSuccess()) << mixedReversedResult->getErrorMessage();
    ASSERT_EQ(mixedReversedResult->getNumTuples(), 0u);

    // A bare boolean parameter, with no comparison to fold around.
    auto boolParam = conn->prepare("MATCH (a:person) WHERE $flag RETURN a.ID;");
    ASSERT_TRUE(boolParam->isSuccess()) << boolParam->getErrorMessage();
    auto boolResult = conn->execute(boolParam.get(), std::make_pair(std::string("flag"), false));
    ASSERT_TRUE(boolResult->isSuccess()) << boolResult->getErrorMessage();
    ASSERT_EQ(boolResult->getNumTuples(), 0u);
}

// The same predicate placed after a WITH that projects only a constant. This gated a MATCH below
// it and used to terminate the process rather than return rows.
TEST_F(ApiTest, ParameterOnlyPredicateAfterConstantWith) {
    auto statement =
        conn->prepare("WITH 1 AS gate WHERE $depth >= 2 MATCH (a:person) RETURN a.ID;");
    ASSERT_TRUE(statement->isSuccess()) << statement->getErrorMessage();
    auto excluded =
        conn->execute(statement.get(), std::make_pair(std::string("depth"), (int64_t)1));
    ASSERT_TRUE(excluded->isSuccess()) << excluded->getErrorMessage();
    ASSERT_EQ(excluded->getNumTuples(), 0u);

    auto included =
        conn->execute(statement.get(), std::make_pair(std::string("depth"), (int64_t)5));
    ASSERT_TRUE(included->isSuccess()) << included->getErrorMessage();
    ASSERT_EQ(included->getNumTuples(), 8u);
}

// Regression test for LadybugDB/ladybug-rust#32: a parameter used inside a COUNT subquery's
// WHERE clause was invisible to the binder's parameter collection, because the parsed subquery
// expression's where clause is not stored as a child expression and visitors did not descend
// into it. When the statement was prepared without parameters, the subquery's parameters were
// never registered, so at execute time the subquery's predicate was replaced by a placeholder
// and changing the parameter values had no effect (stale results).
TEST_F(ApiTest, ParameterizedCountSubqueryWithParameterizedComparison) {
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE IssueUser(id INT64, PRIMARY KEY(id));")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE IssuePost(id INT64, PRIMARY KEY(id));")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE REL TABLE IssueLikes(FROM IssueUser TO IssuePost);")->isSuccess());
    for (auto id = 0; id < 3; id++) {
        ASSERT_TRUE(
            conn->query("CREATE (:IssueUser {id: " + std::to_string(id) + "});")->isSuccess());
        ASSERT_TRUE(
            conn->query("CREATE (:IssuePost {id: " + std::to_string(id) + "});")->isSuccess());
    }
    // u0 likes posts 0,1,2; u1 likes posts 0,1; u2 likes posts 1,2 (mirrors the issue dataset)
    const std::vector<std::pair<int64_t, int64_t>> likes = {{0, 0}, {0, 1}, {0, 2}, {1, 0}, {1, 1},
        {2, 1}, {2, 2}};
    for (auto& [u, p] : likes) {
        ASSERT_TRUE(conn->query("MATCH (u:IssueUser {id: " + std::to_string(u) +
                                "}), (p:IssuePost {id: " + std::to_string(p) +
                                "}) CREATE (u)-[:IssueLikes]->(p);")
                        ->isSuccess());
    }

    // Users that like exactly the posts in $posts, i.e. COUNT{...} = $count.
    const auto query = "MATCH (u:IssueUser) WHERE COUNT { "
                       "MATCH (u)-[:IssueLikes]->(p:IssuePost) WHERE p.id IN $posts "
                       "} = $count RETURN u.id;";
    auto preparedStatement = conn->prepare(query);
    ASSERT_TRUE(preparedStatement->isSuccess()) << preparedStatement->getErrorMessage();

    auto makePostsParam = [](std::vector<int64_t> ids) {
        std::vector<std::unique_ptr<Value>> children;
        children.reserve(ids.size());
        for (auto id : ids) {
            children.push_back(std::make_unique<Value>(id));
        }
        return Value(LogicalType::LIST(LogicalType::INT64()), std::move(children));
    };

    // First execution: users liking exactly posts [1, 2] are u0 and u2.
    auto result = conn->execute(preparedStatement.get(),
        std::make_pair(std::string("posts"), makePostsParam({1, 2})),
        std::make_pair(std::string("count"), (int64_t)2));
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    auto rows = TestHelper::convertResultToString(*result);
    std::sort(rows.begin(), rows.end());
    ASSERT_EQ((std::vector<std::string>{"0", "2"}), rows);

    // Re-executing the SAME prepared statement with changed parameter values must pick up the
    // new values: users liking exactly posts [0, 1] are u0 and u1. Before the fix the $posts
    // parameter was never registered and its values were ignored (stale results).
    result = conn->execute(preparedStatement.get(),
        std::make_pair(std::string("posts"), makePostsParam({0, 1})),
        std::make_pair(std::string("count"), (int64_t)2));
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    rows = TestHelper::convertResultToString(*result);
    std::sort(rows.begin(), rows.end());
    ASSERT_EQ((std::vector<std::string>{"0", "1"}), rows);
}

// Regression test for issue #962: SUM over a CASE whose condition compares a TIMESTAMP column
// against TIMESTAMP($param) must bind when the statement is prepared before parameter values are
// known (the C API defers parameter binding to execute time). During that first bind pass the
// parameter is replaced by an ANY-typed placeholder, so aggregate overload validation has to be
// deferred to the mandatory re-bind instead of failing with "Function SUM did not receive
// correct arguments".
TEST_F(ApiTest, PrepareSumCaseWithTimestampParam) {
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE P (id INT64, ts TIMESTAMP, PRIMARY KEY(id));")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:P {id: 1, ts: TIMESTAMP('2021-01-01')});")->isSuccess());
    const auto query =
        "MATCH (p:P) WITH CASE WHEN p.ts >= TIMESTAMP($s) THEN 1 ELSE 0 END AS v RETURN SUM(v)";
    auto preparedStatement = conn->prepare(query);
    ASSERT_TRUE(preparedStatement->isSuccess()) << preparedStatement->getErrorMessage();
    auto result = conn->execute(preparedStatement.get(),
        std::make_pair(std::string("s"), std::string("2020-01-01 00:00:00")));
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    auto rows = TestHelper::convertResultToString(*result);
    ASSERT_EQ((std::vector<std::string>{"1"}), rows);
}

// list_contains keeps the sorted members of a list it probes for many rows. Re-executing a reused
// plan with another list must not probe the members of the list from an earlier execution.
TEST_F(ApiTest, RepeatedInListParameterCachedPlan) {
    auto makeList = [](int64_t first, int64_t size, bool asStrings) {
        std::vector<std::unique_ptr<Value>> children;
        for (auto x = first; x < first + size; ++x) {
            children.push_back(asStrings ? std::make_unique<Value>(std::to_string(x)) :
                                           std::make_unique<Value>(x));
        }
        auto childType = asStrings ? LogicalType::STRING() : LogicalType::INT64();
        return Value(LogicalType::LIST(std::move(childType)), std::move(children));
    };
    const std::vector<std::string> queries{
        "UNWIND range(0, 4999) AS i WITH i % 100 AS v WHERE v IN $xs RETURN count(*)",
        "UNWIND range(0, 4999) AS i WITH i % 100 AS v, (i % 100) IN $xs AS b WHERE b RETURN "
        "count(*)",
        "UNWIND range(0, 4999) AS i WITH cast(i % 100 AS STRING) AS v WHERE v IN $xs RETURN "
        "count(*)"};
    for (auto q = 0u; q < queries.size(); ++q) {
        auto preparedStatement = conn->prepare(queries[q]);
        ASSERT_TRUE(preparedStatement->isSuccess()) << preparedStatement->getErrorMessage();
        for (auto numThreads : {1u, 4u}) {
            conn->setMaxNumThreadForExec(numThreads);
            // {first, size}: 50 rows per value in range, so the expected count is 50 x overlap.
            const std::vector<std::pair<int64_t, int64_t>> lists{{0, 20}, {50, 20}, {200, 20},
                {90, 20}, {0, 20}, {10, 40}, {200, 16}, {85, 16}};
            for (const auto& [first, size] : lists) {
                const auto overlap = std::max<int64_t>(0,
                    std::min<int64_t>(first + size, 100) - std::max<int64_t>(first, 0));
                auto result = conn->execute(preparedStatement.get(),
                    std::make_pair(std::string("xs"), makeList(first, size, q == 2)));
                ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
                ASSERT_EQ((std::vector<std::string>{std::to_string(50 * overlap)}),
                    TestHelper::convertResultToString(*result))
                    << queries[q] << " threads " << numThreads << " list " << first << "+" << size;
            }
            ASSERT_TRUE(cachedPlanExists(conn.get(), *preparedStatement));
        }
    }
}

// A reused plan (a scan, as `v` has no index) must see each execution's list, also one shorter
// than the list the plan was built with, and a literal list must give every worker thread the same
// members. This guards results only: whether threads share or copy the value is not observable.
TEST_F(ApiTest, LiteralAndParameterListsSharedAcrossThreads) {
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE N(id INT64, v INT64, PRIMARY KEY(id))")->isSuccess());
    ASSERT_TRUE(conn->query("COPY N FROM (UNWIND range(0, 199999) AS i RETURN i, i)")->isSuccess());
    conn->setMaxNumThreadForExec(4);
    auto makeList = [](int64_t first, int64_t size) {
        std::vector<std::unique_ptr<Value>> children;
        for (auto x = first; x < first + size; ++x) {
            children.push_back(std::make_unique<Value>(x));
        }
        return Value(LogicalType::LIST(LogicalType::INT64()), std::move(children));
    };
    auto preparedStatement = conn->prepare("MATCH (n:N) WHERE n.v IN $xs RETURN count(*)");
    ASSERT_TRUE(preparedStatement->isSuccess()) << preparedStatement->getErrorMessage();
    // {first, size, expected count}
    const std::vector<std::tuple<int64_t, int64_t, int64_t>> lists{{1000, 50000, 50000}, {7, 1, 1},
        {199990, 20, 10}, {-5, 3, 0}, {0, 0, 0}, {0, 100000, 100000}, {42, 2, 2}};
    for (const auto& [first, size, expected] : lists) {
        auto result = conn->execute(preparedStatement.get(),
            std::make_pair(std::string("xs"), makeList(first, size)));
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        ASSERT_EQ((std::vector<std::string>{std::to_string(expected)}),
            TestHelper::convertResultToString(*result))
            << "list " << first << "+" << size;
    }
    ASSERT_TRUE(cachedPlanExists(conn.get(), *preparedStatement));
    std::string literal = "[";
    for (auto x = 0; x < 2000; ++x) {
        literal += (x == 0 ? "" : ", ") + std::to_string(x * 100);
    }
    literal += "]";
    for (auto run = 0; run < 3; ++run) {
        auto result = conn->query("MATCH (n:N) WHERE n.v IN " + literal + " RETURN count(*)");
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        ASSERT_EQ((std::vector<std::string>{"2000"}), TestHelper::convertResultToString(*result))
            << "run " << run;
    }
}

// Control: the same query shape with a timestamp literal needs no parameter resolution.
TEST_F(ApiTest, SumCaseWithTimestampLiteral) {
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE P (id INT64, ts TIMESTAMP, PRIMARY KEY(id));")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:P {id: 1, ts: TIMESTAMP('2021-01-01')});")->isSuccess());
    const auto query = "MATCH (p:P) WITH CASE WHEN p.ts >= TIMESTAMP('2020-01-01 00:00:00') THEN 1 "
                       "ELSE 0 END AS v RETURN SUM(v)";
    auto result = conn->query(query);
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    auto rows = TestHelper::convertResultToString(*result);
    ASSERT_EQ((std::vector<std::string>{"1"}), rows);
}

// Direct aggregate over a CASE mixing a stored column with a parameter-dependent call.
TEST_F(ApiTest, SumDirectCaseWithTimestampParam) {
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE P (id INT64, ts TIMESTAMP, PRIMARY KEY(id));")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:P {id: 1, ts: TIMESTAMP('2021-01-01')});")->isSuccess());
    const auto query = "MATCH (p:P) RETURN SUM(CASE WHEN p.ts >= TIMESTAMP($s) THEN 1 ELSE 0 END)";
    auto preparedStatement = conn->prepare(query);
    ASSERT_TRUE(preparedStatement->isSuccess()) << preparedStatement->getErrorMessage();
    auto result = conn->execute(preparedStatement.get(),
        std::make_pair(std::string("s"), std::string("2020-01-01 00:00:00")));
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    auto rows = TestHelper::convertResultToString(*result);
    ASSERT_EQ((std::vector<std::string>{"1"}), rows);
}

// Multi-argument aggregates must defer binding too when only some inputs are unresolved ANY
// placeholders: here the aggregated value is ANY while the percentile literal is DOUBLE, so the
// (ANY, DOUBLE) input has no exact overload during the first bind pass.
TEST_F(ApiTest, PreparePercentileDiscMixedAnyWithTimestampParam) {
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE P (id INT64, ts TIMESTAMP, PRIMARY KEY(id));")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:P {id: 1, ts: TIMESTAMP('2021-01-01')});")->isSuccess());
    const auto query = "MATCH (p:P) WITH CASE WHEN p.ts >= TIMESTAMP($s) THEN 1 ELSE 0 END AS v "
                       "RETURN PERCENTILEDISC(v, 0.5)";
    auto preparedStatement = conn->prepare(query);
    ASSERT_TRUE(preparedStatement->isSuccess()) << preparedStatement->getErrorMessage();
    auto result = conn->execute(preparedStatement.get(),
        std::make_pair(std::string("s"), std::string("2020-01-01 00:00:00")));
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    auto rows = TestHelper::convertResultToString(*result);
    ASSERT_EQ((std::vector<std::string>{"1"}), rows);
}

// Regression test for https://github.com/LadybugDB/ladybug/issues/985: re-executing a query
// with different SKIP/LIMIT parameter values returned the first call's page. Parameters
// baked into a plan at plan-build time (skip/limit frozen to uint64_t by the mapper, or
// evaluated numbers baked into operators by optimizers) go stale on the cached
// physical-plan fast path, which only re-checks parameter types. Statements with baked
// parameters now always rebind/replan and never populate or serve the plan cache; the
// bake check is operator-agnostic (ParameterExpression::wasBakedIntoPlan), so future
// baking operators are covered too.
TEST_F(ApiTest, RepeatedExecuteParameterizedSkipLimit985) {
    ASSERT_TRUE(conn->query("CREATE NODE TABLE P985(id INT64, PRIMARY KEY(id))")->isSuccess());
    for (auto i = 0; i < 6; ++i) {
        ASSERT_TRUE(conn->query("CREATE (:P985 {id: " + std::to_string(i) + "})")->isSuccess());
    }
    auto makeSkipLimitParams = [](int64_t skip, int64_t limit) {
        std::unordered_map<std::string, std::unique_ptr<Value>> params;
        params["o"] = std::make_unique<Value>(skip);
        params["l"] = std::make_unique<Value>(limit);
        return params;
    };
    auto runPage = [&](PreparedStatement* ps, int64_t skip, int64_t limit) {
        auto result = conn->executeWithParams(ps, makeSkipLimitParams(skip, limit));
        EXPECT_TRUE(result->isSuccess()) << result->getErrorMessage();
        return TestHelper::convertResultToString(*result, true /* checkOutputOrder */);
    };

    // ORDER BY + SKIP/LIMIT parameters: TopK path.
    auto topKStmt = conn->prepareWithParams(
        "MATCH (p:P985) RETURN p.id ORDER BY p.id SKIP $o LIMIT $l", makeSkipLimitParams(0, 2));
    ASSERT_TRUE(topKStmt->isSuccess()) << topKStmt->getErrorMessage();
    ASSERT_EQ((std::vector<std::string>{"0", "1"}), runPage(topKStmt.get(), 0, 2));
    ASSERT_EQ((std::vector<std::string>{"0", "1", "2", "3", "4", "5"}),
        runPage(topKStmt.get(), 0, 10));
    ASSERT_EQ((std::vector<std::string>{"4", "5"}), runPage(topKStmt.get(), 4, 2));
    ASSERT_EQ((std::vector<std::string>{"2", "3", "4"}), runPage(topKStmt.get(), 2, 3));
    // Parameterized SKIP/LIMIT must stay off the physical-plan fast path.
    ASSERT_FALSE(cachedPlanExists(conn.get(), *topKStmt));

    // Bare SKIP/LIMIT parameters without ORDER BY: Skip/Limit path (unordered comparison:
    // paging without ORDER BY has no defined row order).
    auto limitStmt = conn->prepareWithParams("MATCH (p:P985) RETURN p.id SKIP $o LIMIT $l",
        makeSkipLimitParams(0, 2));
    ASSERT_TRUE(limitStmt->isSuccess()) << limitStmt->getErrorMessage();
    auto runUnorderedPage = [&](int64_t skip, int64_t limit) {
        auto result = conn->executeWithParams(limitStmt.get(), makeSkipLimitParams(skip, limit));
        EXPECT_TRUE(result->isSuccess()) << result->getErrorMessage();
        return TestHelper::convertResultToString(*result);
    };
    ASSERT_EQ((std::vector<std::string>{"0", "1"}), runUnorderedPage(0, 2));
    ASSERT_EQ((std::vector<std::string>{"4", "5"}), runUnorderedPage(4, 2));
    ASSERT_FALSE(cachedPlanExists(conn.get(), *limitStmt));

    // DISTINCT + ORDER BY + SKIP/LIMIT parameters: the limit-push-down optimizer bakes
    // evaluated numbers into the logical DISTINCT operator itself, so correctness here
    // requires a full replan, not just skipping the physical-plan cache.
    auto distinctStmt = conn->prepareWithParams(
        "MATCH (p:P985) RETURN DISTINCT p.id ORDER BY p.id SKIP $o LIMIT $l",
        makeSkipLimitParams(0, 2));
    ASSERT_TRUE(distinctStmt->isSuccess()) << distinctStmt->getErrorMessage();
    ASSERT_EQ((std::vector<std::string>{"0", "1"}), runPage(distinctStmt.get(), 0, 2));
    ASSERT_EQ((std::vector<std::string>{"0", "1", "2", "3", "4", "5"}),
        runPage(distinctStmt.get(), 0, 10));
    ASSERT_EQ((std::vector<std::string>{"4", "5"}), runPage(distinctStmt.get(), 4, 2));
    ASSERT_FALSE(cachedPlanExists(conn.get(), *distinctStmt));

    // WITH + SKIP/LIMIT parameters (second shape from the issue report).
    auto withStmt = conn->prepareWithParams(
        "MATCH (p:P985) WITH p.id AS id ORDER BY id SKIP $o LIMIT $l RETURN count(id)",
        makeSkipLimitParams(0, 2));
    ASSERT_TRUE(withStmt->isSuccess()) << withStmt->getErrorMessage();
    auto runCount = [&](int64_t skip, int64_t limit) {
        auto result = conn->executeWithParams(withStmt.get(), makeSkipLimitParams(skip, limit));
        EXPECT_TRUE(result->isSuccess()) << result->getErrorMessage();
        return TestHelper::convertResultToString(*result);
    };
    ASSERT_EQ(std::vector<std::string>{"2"}, runCount(0, 2));
    ASSERT_EQ(std::vector<std::string>{"6"}, runCount(0, 10));
    ASSERT_EQ(std::vector<std::string>{"2"}, runCount(4, 2));

    // Literal SKIP/LIMIT still goes through the fast path and stays correct.
    auto literalStmt = conn->prepare("MATCH (p:P985) RETURN p.id ORDER BY p.id SKIP 0 LIMIT 3");
    ASSERT_TRUE(literalStmt->isSuccess()) << literalStmt->getErrorMessage();
    for (auto run = 0; run < 2; ++run) {
        auto result = conn->execute(literalStmt.get());
        ASSERT_TRUE(result->isSuccess()) << "run " << run;
        ASSERT_EQ((std::vector<std::string>{"0", "1", "2"}),
            TestHelper::convertResultToString(*result, true /* checkOutputOrder */))
            << "run " << run;
    }
    ASSERT_TRUE(cachedPlanExists(conn.get(), *literalStmt));
}

TEST_F(ApiTest, GDSSharedStateResetForReuse) {
    // Simulates two executions of a cached GDS table-function plan sharing one
    // GDSFuncSharedState (TableFunctionCall::copy() shares it between the cached
    // template and the executing clone). mergeLocalTables() moves block collections
    // out of the pooled local tables, so without a reset the second execution
    // re-claims moved-from tables: stale rows are re-merged and the merge can crash.
    auto* mm = getMemoryManager(*database);
    lbug::processor::FactorizedTableSchema schema;
    schema.appendColumn(
        lbug::processor::ColumnSchema(false /*isUnFlat*/, 0 /*groupID*/, 8 /*numBytes*/));
    auto globalTable = std::make_shared<lbug::processor::FactorizedTable>(mm, schema.copy());
    lbug::function::GDSFuncSharedState sharedState(globalTable, nullptr /*graph*/);
    auto runExecution = [&](int64_t value) {
        auto* localTable = sharedState.factorizedTablePool.claimLocalTable(mm);
        ValueVector vector(LogicalType::INT64(), mm);
        vector.state = DataChunkState::getSingleValueDataChunkState();
        vector.setValue(0, value);
        localTable->append({&vector});
        sharedState.factorizedTablePool.returnLocalTable(localTable);
        sharedState.factorizedTablePool.mergeLocalTables();
    };
    runExecution(1);
    ASSERT_EQ(1u, globalTable->getNumTuples());
    // What TableFunctionCall::prepareForReuse() runs on the cached-plan fast path.
    sharedState.resetState();
    runExecution(2);
    ASSERT_EQ(1u, globalTable->getNumTuples())
        << "second execution must see only its own rows, not the first execution's";
}

TEST_F(ApiTest, RepeatedFileScanCachedPlanExecution1161) {
    // Regression test for https://github.com/LadybugDB/ladybug/issues/1161:
    // re-executing a prepared LOAD FROM returned no rows because ScanFileSharedState
    // (and its CSV/parquet/npy subclasses) inherited the no-op TableFuncSharedState::resetState,
    // so fileIdx/blockIdx stayed at end-of-file on the cached-plan fast path.
    const auto csvPath = TestHelper::getTempDir("scan1161") + "/scan1161.csv";
    {
        std::ofstream out(csvPath);
        out << "id\n1\n2\n3\n";
    }
    auto query = "LOAD FROM \"" + csvPath + "\" (header=true) RETURN count(*) + $v";
    auto makeVParams = [](int64_t v) {
        std::unordered_map<std::string, std::unique_ptr<Value>> p;
        p["v"] = std::make_unique<Value>(v);
        return p;
    };
    auto stmt = conn->prepareWithParams(query, makeVParams(0));
    ASSERT_TRUE(stmt->isSuccess()) << stmt->getErrorMessage();
    auto runWithV = [&](int64_t v) {
        auto result = conn->executeWithParams(stmt.get(), makeVParams(v));
        EXPECT_TRUE(result->isSuccess()) << result->getErrorMessage();
        EXPECT_TRUE(result->hasNext());
        auto tuple = result->getNext();
        return tuple->getValue(0)->getValue<int64_t>();
    };
    ASSERT_EQ(3, runWithV(0));
    ASSERT_EQ(103, runWithV(100));
    ASSERT_EQ(3, runWithV(0));
}

TEST_F(ApiTest, PreparedCreateAfterAlterTableAdd1158) {
    // Regression test for https://github.com/LadybugDB/ladybug/issues/1158: reusing a
    // parameterized CREATE prepared before ALTER TABLE ADD shifted the new column.
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE P1158(id INT64 PRIMARY KEY, age INT64)")->isSuccess());
    auto makeParams = [](int64_t id, int64_t age) {
        std::unordered_map<std::string, std::unique_ptr<Value>> p;
        p["id"] = std::make_unique<Value>(id);
        p["age"] = std::make_unique<Value>(age);
        return p;
    };
    auto insert =
        conn->prepareWithParams("CREATE (:P1158 {id: $id, age: $age})", makeParams(1, 10));
    ASSERT_TRUE(insert->isSuccess()) << insert->getErrorMessage();
    ASSERT_TRUE(conn->executeWithParams(insert.get(), makeParams(1, 10))->isSuccess());
    ASSERT_TRUE(conn->query("ALTER TABLE P1158 ADD c INT64 DEFAULT 2")->isSuccess());
    // Reuses the statement prepared before the ALTER; must rebind against the new schema.
    ASSERT_TRUE(conn->executeWithParams(insert.get(), makeParams(2, 20))->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:P1158 {id: 3, age: 30})")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:P1158 {id: 4, age: 40, c: 9})")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT")->isSuccess());
    auto result = conn->query("MATCH (p:P1158) RETURN p.id, p.c ORDER BY p.id");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ((std::vector<std::string>{"1|2", "2|2", "3|2", "4|9"}),
        TestHelper::convertResultToString(*result, true /* checkOutputOrder */));
}

TEST_F(ApiTest, ConcurrentCheckpointRead1160) {
    // Regression test for https://github.com/LadybugDB/ladybug/issues/1160: planning a read
    // while another connection checkpoints raced on PropertyDefinitionCollection::columnIDs
    // (checkpoint vacuum clear()/emplace() vs getColumnID at()), throwing unordered_map::at
    // or segfaulting.
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE P1160(id INT64 PRIMARY KEY, age INT64)")->isSuccess());
    ASSERT_TRUE(
        conn->query("UNWIND range(0, 40) AS i CREATE (:P1160 {id: i, age: i})")->isSuccess());
    std::atomic<bool> done{false};
    std::atomic<int> failures{0};
    auto readerFn = [&]() {
        auto readerConn = std::make_unique<Connection>(database.get());
        while (!done.load()) {
            auto result = readerConn->query("MATCH (p:P1160) RETURN count(*), sum(p.age)");
            if (!result->isSuccess()) {
                failures.fetch_add(1);
            }
        }
    };
    const int numReaders = 2;
    std::vector<std::thread> readers;
    for (int i = 0; i < numReaders; ++i) {
        readers.emplace_back(readerFn);
    }
    auto makeParams = [](int64_t id, int64_t v) {
        std::unordered_map<std::string, std::unique_ptr<Value>> p;
        p["id"] = std::make_unique<Value>(id);
        p["v"] = std::make_unique<Value>(v);
        return p;
    };
    auto update =
        conn->prepareWithParams("MATCH (p:P1160 {id: $id}) SET p.age = $v", makeParams(0, 0));
    ASSERT_TRUE(update->isSuccess());
    for (int i = 0; i < 500; ++i) {
        auto r = conn->executeWithParams(update.get(), makeParams(i % 41, i));
        ASSERT_TRUE(r->isSuccess()) << r->getErrorMessage();
        if (i % 10 == 0) {
            ASSERT_TRUE(conn->query("CHECKPOINT")->isSuccess());
        }
    }
    done.store(true);
    for (auto& t : readers) {
        t.join();
    }
    EXPECT_EQ(0, failures.load());
}

static std::unordered_map<std::string, std::unique_ptr<Value>> paramMap(const std::string& name,
    int64_t value) {
    std::unordered_map<std::string, std::unique_ptr<Value>> params;
    params[name] = std::make_unique<Value>(value);
    return params;
}

TEST_F(ApiTest, PreparedNodeScanAfterCheckpointRenumbersColumns) {
    // CHECKPOINT vacuums the dropped column, so score moves from column 2 to column 1.
    ASSERT_TRUE(conn->query("CREATE NODE TABLE P1220(id INT64 PRIMARY KEY)")->isSuccess());
    ASSERT_TRUE(conn->query("ALTER TABLE P1220 ADD tmp INT64")->isSuccess());
    ASSERT_TRUE(conn->query("ALTER TABLE P1220 DROP tmp")->isSuccess());
    ASSERT_TRUE(conn->query("UNWIND range(1, 5) AS i CREATE (:P1220 {id: i})")->isSuccess());
    ASSERT_TRUE(conn->query("ALTER TABLE P1220 ADD score INT64 DEFAULT 7")->isSuccess());
    auto count = conn->prepareWithParams("MATCH (p:P1220) WHERE p.score = $s RETURN count(*)",
        paramMap("s", 7));
    ASSERT_TRUE(count->isSuccess()) << count->getErrorMessage();
    auto* catalog = database->getCatalog();
    const auto planVersion = catalog->getPlanVersion();
    for (auto i = 0; i < 3; i++) {
        auto result = conn->executeWithParams(count.get(), paramMap("s", 7));
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        ASSERT_EQ(std::vector<std::string>{"5"}, TestHelper::convertResultToString(*result));
        ASSERT_TRUE(conn->query("CHECKPOINT")->isSuccess());
        // Only the first CHECKPOINT renumbers; later ones must not force a rebind.
        ASSERT_EQ(planVersion + 1, catalog->getPlanVersion());
    }
}

TEST_F(ApiTest, PreparedStatsInfoAfterRolledBackDrop1423) {
    // A ROLLBACK frees the catalog entry the statement was bound against. Re-executing it
    // rebinds (a plan bound under uncommitted catalog changes is always treated as stale)
    // instead of reading the freed entry, so the restored columns come back.
    ASSERT_TRUE(conn->query("CREATE NODE TABLE U1423(id INT64 PRIMARY KEY, a INT64, b INT64)")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:U1423 {id: 1, a: 7, b: 10}), (:U1423 {id: 2, a: 7, b: 10}), "
                            "(:U1423 {id: 3, a: 7, b: 20})")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION")->isSuccess());
    ASSERT_TRUE(conn->query("ALTER TABLE U1423 DROP a")->isSuccess());
    auto stats = conn->prepare("CALL stats_info('U1423') RETURN *");
    ASSERT_TRUE(stats->isSuccess()) << stats->getErrorMessage();
    auto result = conn->execute(stats.get());
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(std::vector<std::string>{"3|3|2"}, TestHelper::convertResultToString(*result));
    ASSERT_TRUE(conn->query("ROLLBACK")->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (u:U1423) RETURN count(*)")->isSuccess());
    result = conn->execute(stats.get());
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    // The DROP-time plan is stale after the ROLLBACK, so this rebinds against the restored
    // (id, a, b) entry and reports all three columns instead of the DROP-time two.
    ASSERT_EQ(std::vector<std::string>{"3|3|1|2"}, TestHelper::convertResultToString(*result));
    // The rebound plan carries the restored column IDs, so a pending row merges by ID.
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:U1423 {id: 4, a: 10, b: 30})")->isSuccess());
    result = conn->execute(stats.get());
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(std::vector<std::string>{"4|4|2|3"}, TestHelper::convertResultToString(*result));
    ASSERT_TRUE(conn->query("ROLLBACK")->isSuccess());
}

TEST_F(ApiTest, PreparedRelScanAfterCheckpointRenumbersColumns) {
    ASSERT_TRUE(conn->query("CREATE NODE TABLE N1220(id INT64 PRIMARY KEY)")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE REL TABLE R1220(FROM N1220 TO N1220, tmp INT64)")->isSuccess());
    ASSERT_TRUE(conn->query("ALTER TABLE R1220 DROP tmp")->isSuccess());
    ASSERT_TRUE(conn->query("UNWIND range(1, 5) AS i CREATE (:N1220 {id: i})")->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (a:N1220), (b:N1220) WHERE a.id = b.id CREATE (a)-[:R1220]->(b)")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("ALTER TABLE R1220 ADD w INT64 DEFAULT 7")->isSuccess());
    auto count = conn->prepareWithParams(
        "MATCH (:N1220)-[r:R1220]->(:N1220) WHERE r.w = $w RETURN count(*)", paramMap("w", 7));
    ASSERT_TRUE(count->isSuccess()) << count->getErrorMessage();
    for (auto i = 0; i < 2; i++) {
        auto result = conn->executeWithParams(count.get(), paramMap("w", 7));
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        ASSERT_EQ(std::vector<std::string>{"5"}, TestHelper::convertResultToString(*result));
        ASSERT_TRUE(conn->query("CHECKPOINT")->isSuccess());
    }
}

TEST_F(ApiTest, DestroyPreparedStatementWhileAnotherExecutes) {
    auto kept = conn->prepare("RETURN $x + 1");
    ASSERT_TRUE(kept->isSuccess()) << kept->getErrorMessage();
    std::atomic<bool> stop{false};
    std::thread destroyer([&] {
        while (!stop.load()) {
            std::vector<std::unique_ptr<PreparedStatement>> statements;
            for (auto i = 0; i < 64; i++) {
                statements.push_back(conn->prepare("RETURN $y"));
            }
        }
    });
    std::string firstWrong;
    try {
        for (auto i = 0; i < 2000 && firstWrong.empty(); i++) {
            auto result = conn->execute(kept.get(), std::make_pair(std::string("x"), i));
            auto actual =
                result->isSuccess() ? result->getNext()->toString() : result->getErrorMessage();
            if (actual != std::to_string(i + 1) + "\n") {
                firstWrong = actual;
            }
        }
    } catch (std::exception& e) {
        firstWrong = e.what();
    }
    stop.store(true);
    destroyer.join();
    ASSERT_EQ(firstWrong, "");
}

static std::unique_ptr<Database> createSmallBufferPoolDatabase(uint64_t numThreads = 1) {
    SystemConfig config;
    config.bufferPoolSize = 64 * 1024 * 1024;
    config.maxNumThreads = numThreads;
    return std::make_unique<Database>(":memory:", config);
}

static void assertBufferPoolFull(QueryResult& result) {
    ASSERT_FALSE(result.isSuccess());
    ASSERT_NE(result.getErrorMessage().find("buffer pool is full"), std::string::npos)
        << result.getErrorMessage();
}

// A cached physical plan shares operator states with the plan that ran, so a failed execution
// must not leave the tuples it had collected pinned in the buffer pool for other queries (#1933).
TEST_F(ApiTest, FailedExecutionReleasesCachedPlanMemory) {
    auto database = createSmallBufferPoolDatabase();
    auto conn1 = std::make_unique<Connection>(database.get());
    auto conn2 = std::make_unique<Connection>(database.get());
    auto prepared = conn1->prepare("UNWIND range(1, $n) AS x RETURN count(DISTINCT x)");
    ASSERT_TRUE(prepared->isSuccess()) << prepared->getErrorMessage();
    assertBufferPoolFull(
        *conn1->execute(prepared.get(), std::make_pair(std::string("n"), int64_t{4000000})));
    auto other = conn2->query("UNWIND range(1, 200000) AS x RETURN count(DISTINCT x)");
    ASSERT_TRUE(other->isSuccess()) << other->getErrorMessage();
    checkTuple(other->getNext().get(), "200000\n");
    ASSERT_FALSE(cachedPlanExists(conn1.get(), *prepared));
    auto again = conn1->execute(prepared.get(), std::make_pair(std::string("n"), int64_t{10}));
    ASSERT_TRUE(again->isSuccess()) << again->getErrorMessage();
    checkTuple(again->getNext().get(), "10\n");
    ASSERT_TRUE(cachedPlanExists(conn1.get(), *prepared));
}

// A failed execution drops the cached plan, so the next one maps the same logical plan again; its
// semi-mask targets must not grow with every failure.
TEST_F(ApiTest, FailedExecutionsKeepSemiMaskTargets) {
    auto prepared = conn->prepare("MATCH (a:person)-[:knows*1..2 (r, n | WHERE n.age > 20)]->"
                                  "(b:person) WHERE a.ID = 0 RETURN count(*), sum(to_int64($s))");
    ASSERT_TRUE(prepared->isSuccess()) << prepared->getErrorMessage();
    const auto& manager = conn->getClientContext()->getCachedPreparedStatementManager();
    std::vector<uint64_t> numTargets;
    for (auto run = 0; run < 3; run++) {
        auto failed =
            conn->execute(prepared.get(), std::make_pair(std::string("s"), std::string("x")));
        ASSERT_FALSE(failed->isSuccess());
        auto result =
            conn->execute(prepared.get(), std::make_pair(std::string("s"), std::string("0")));
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        EXPECT_EQ(TestHelper::convertResultToString(*result), std::vector<std::string>{"9|0"});
        const auto& plan = *manager.getCachedStatement(prepared->getName())->logicalPlan;
        numTargets.push_back(countSemiMaskTargets(*plan.getLastOperator()));
    }
    EXPECT_GT(numTargets[0], 0u);
    EXPECT_EQ(numTargets, std::vector<uint64_t>(3, numTargets[0]));
}

static uint64_t countPooledPlans(Connection* conn, const PreparedStatement& ps) {
    auto* cachedStatement =
        conn->getClientContext()->getCachedPreparedStatementManager().getCachedStatement(
            ps.getName());
    std::lock_guard lock{cachedStatement->physicalPlanPoolMutex};
    uint64_t count = 0;
    for (const auto& [thread, plans] : cachedStatement->physicalPlanPool) {
        count += plans.size();
    }
    return count;
}

// Pooled plans share the template's operator states too. Plans are pooled per thread, so the
// statement first runs twice on another thread, leaving one plan in that thread's pool.
TEST_F(ApiTest, FailedExecutionReleasesPooledPlanMemory) {
    auto database = createSmallBufferPoolDatabase();
    auto conn1 = std::make_unique<Connection>(database.get());
    auto conn2 = std::make_unique<Connection>(database.get());
    auto prepared = conn1->prepare("UNWIND range(1, $n) AS x RETURN count(DISTINCT x)");
    ASSERT_TRUE(prepared->isSuccess()) << prepared->getErrorMessage();
    std::thread([&] {
        for (auto run = 0; run < 2; run++) {
            auto result =
                conn1->execute(prepared.get(), std::make_pair(std::string("n"), int64_t{10}));
            ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        }
    }).join();
    ASSERT_EQ(countPooledPlans(conn1.get(), *prepared), 1u);
    assertBufferPoolFull(
        *conn1->execute(prepared.get(), std::make_pair(std::string("n"), int64_t{4000000})));
    auto other = conn2->query("UNWIND range(1, 200000) AS x RETURN count(DISTINCT x)");
    ASSERT_TRUE(other->isSuccess()) << other->getErrorMessage();
    checkTuple(other->getNext().get(), "200000\n");
    ASSERT_EQ(countPooledPlans(conn1.get(), *prepared), 0u);
}

// The issue's graph and its failing query; the follow-up query runs as a literal (#1933).
TEST_F(ApiTest, FailedVarLengthExecutionReleasesCachedPlanMemory) {
    auto database = createSmallBufferPoolDatabase();
    auto connection = std::make_unique<Connection>(database.get());
    // Two parallel edges each way: the number of paths doubles with every hop.
    for (auto query : {"CREATE NODE TABLE N(id INT64, PRIMARY KEY(id))",
             "CREATE REL TABLE R(FROM N TO N)", "CREATE (:N {id: 0}), (:N {id: 1})",
             "MATCH (a:N {id: 0}), (b:N {id: 1}) CREATE (a)-[:R]->(b), (a)-[:R]->(b), "
             "(b)-[:R]->(a), (b)-[:R]->(a)"}) {
        auto result = connection->query(query);
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    }
    auto prepared = connection->prepare("MATCH (a:N {id: $id})-[:R*1..30]->(b:N) RETURN count(*)");
    ASSERT_TRUE(prepared->isSuccess()) << prepared->getErrorMessage();
    assertBufferPoolFull(
        *connection->execute(prepared.get(), std::make_pair(std::string("id"), int64_t{0})));
    auto other = connection->query("UNWIND range(1, 1000000) AS x RETURN count(DISTINCT x)");
    ASSERT_TRUE(other->isSuccess()) << other->getErrorMessage();
    checkTuple(other->getNext().get(), "1000000\n");
}

// A cached plan that binds projected-graph state must rebind after each graph mutation
// (#2016). Test add-native, add-Cypher, and drop separately so a missing bump on any one
// path cannot be masked by another mutation bumping the global plan version.
TEST_F(ApiTest, PreparedStatementRebindsAfterNativeProjectedGraphAdded) {
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE PGraphNode(id INT64, PRIMARY KEY(id));")->isSuccess());
    auto prepared = conn->prepare("CALL SHOW_PROJECTED_GRAPHS() RETURN name;");
    ASSERT_TRUE(prepared->isSuccess()) << prepared->getErrorMessage();

    auto result = conn->execute(prepared.get());
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_FALSE(result->hasNext());

    ASSERT_TRUE(
        conn->query("CALL PROJECT_GRAPH('pg', {'PGraphNode': 'n.id > 0'}, []);")->isSuccess());

    result = conn->execute(prepared.get());
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_TRUE(result->hasNext());
    checkTuple(result->getNext().get(), "pg\n");
    ASSERT_FALSE(result->hasNext());
}

TEST_F(ApiTest, PreparedStatementRebindsAfterCypherProjectedGraphAdded) {
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE PGraphNode(id INT64, PRIMARY KEY(id));")->isSuccess());
    auto prepared = conn->prepare("CALL SHOW_PROJECTED_GRAPHS() RETURN name;");
    ASSERT_TRUE(prepared->isSuccess()) << prepared->getErrorMessage();

    auto result = conn->execute(prepared.get());
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_FALSE(result->hasNext());

    ASSERT_TRUE(conn->query("CALL PROJECT_GRAPH_CYPHER('pgc', "
                            "'MATCH (n:PGraphNode) RETURN n');")
                    ->isSuccess());

    result = conn->execute(prepared.get());
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_TRUE(result->hasNext());
    checkTuple(result->getNext().get(), "pgc\n");
    ASSERT_FALSE(result->hasNext());
}

TEST_F(ApiTest, PreparedStatementRebindsAfterProjectedGraphDropped) {
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE PGraphNode(id INT64, PRIMARY KEY(id));")->isSuccess());
    ASSERT_TRUE(
        conn->query("CALL PROJECT_GRAPH('pg', {'PGraphNode': 'n.id > 0'}, []);")->isSuccess());
    auto prepared = conn->prepare("CALL PROJECTED_GRAPH_INFO('pg') RETURN predicate;");
    ASSERT_TRUE(prepared->isSuccess()) << prepared->getErrorMessage();

    auto result = conn->execute(prepared.get());
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_TRUE(result->hasNext());
    checkTuple(result->getNext().get(), "n.id > 0\n");
    ASSERT_FALSE(result->hasNext());

    ASSERT_TRUE(conn->query("CALL DROP_PROJECTED_GRAPH('pg');")->isSuccess());

    result = conn->execute(prepared.get());
    ASSERT_FALSE(result->isSuccess());
    ASSERT_NE(result->getErrorMessage().find("Graph pg does not exist."), std::string::npos)
        << result->getErrorMessage();
}

// A cached plan's template shares operator states with the plan that ran. A successful execution
// must not leave the rows those states collected in the buffer pool once its result is closed
// (#1935). The statement runs twice, so the second execution starts from released states.
static void assertExecutionReleasesCollectedRows(const std::vector<const char*>& setup,
    const char* query, const char* parameter, int64_t value, uint64_t numThreads = 1) {
    auto database = createSmallBufferPoolDatabase(numThreads);
    auto connection = std::make_unique<Connection>(database.get());
    for (auto setupQuery : setup) {
        auto result = connection->query(setupQuery);
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    }
    auto prepared = connection->prepare(query);
    ASSERT_TRUE(prepared->isSuccess()) << prepared->getErrorMessage();
    std::vector<std::string> firstTuples;
    for (auto run = 0; run < 2; run++) {
        auto result =
            connection->execute(prepared.get(), std::make_pair(std::string(parameter), value));
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        firstTuples.push_back(std::to_string(result->getNumTuples()) + " rows, first " +
                              result->getNext()->toString());
    }
    ASSERT_EQ(firstTuples[0], firstTuples[1]);
    ASSERT_TRUE(cachedPlanExists(connection.get(), *prepared));
    auto other = connection->query("UNWIND range(1, 1600000) AS x RETURN count(DISTINCT x)");
    ASSERT_TRUE(other->isSuccess()) << other->getErrorMessage();
    checkTuple(other->getNext().get(), "1600000\n");
}

TEST_F(ApiTest, ExecutionReleasesResultRows) {
    assertExecutionReleasesCollectedRows({}, "UNWIND range(1, $n) AS x RETURN x", "n", 3000000);
}

TEST_F(ApiTest, ExecutionReleasesSortedRows) {
    assertExecutionReleasesCollectedRows({}, "UNWIND range(1, $n) AS x RETURN x ORDER BY x", "n",
        1000000);
}

TEST_F(ApiTest, ExecutionReleasesTopKRows) {
    assertExecutionReleasesCollectedRows({},
        "UNWIND range(1, $n) AS x RETURN x ORDER BY x LIMIT 500000", "n", 1000000);
}

TEST_F(ApiTest, ExecutionReleasesGroups) {
    assertExecutionReleasesCollectedRows({},
        "UNWIND range(1, $n) AS x WITH x AS k, count(*) AS c RETURN count(*)", "n", 800000);
}

// Several threads spread the groups over all partitions of the shared state.
TEST_F(ApiTest, ExecutionReleasesGroupsOfAllPartitions) {
    assertExecutionReleasesCollectedRows({},
        "UNWIND range(1, $n) AS x WITH x AS k, count(*) AS c RETURN count(*)", "n", 800000, 4);
}

TEST_F(ApiTest, ExecutionReleasesDistinctValuesOfGroups) {
    assertExecutionReleasesCollectedRows({},
        "UNWIND range(1, $n) AS x WITH x % 1000 AS k, count(DISTINCT x) AS c RETURN count(*)", "n",
        800000);
}

TEST_F(ApiTest, ExecutionReleasesCollectedList) {
    assertExecutionReleasesCollectedRows({}, "UNWIND range(1, $n) AS x RETURN size(collect(x))",
        "n", 1500000);
}

TEST_F(ApiTest, ExecutionReleasesHashJoinBuildRows) {
    assertExecutionReleasesCollectedRows({"CREATE NODE TABLE M(id INT64, PRIMARY KEY(id))",
                                             "UNWIND range(1, 300000) AS x CREATE (:M {id: x})"},
        "MATCH (a:M), (b:M) WHERE a.id = b.id AND a.id > $z RETURN count(*)", "z", 0);
}

TEST_F(ApiTest, ExecutionReleasesUnionBranchRows) {
    assertExecutionReleasesCollectedRows({},
        "UNWIND range(1, $n) AS x RETURN x UNION ALL UNWIND range(1, $n) AS x RETURN x", "n",
        1000000);
}

// The graph of #1933: two parallel edges each way, so the number of paths doubles with every hop.
TEST_F(ApiTest, ExecutionReleasesVarLengthRows) {
    assertExecutionReleasesCollectedRows(
        {"CREATE NODE TABLE N(id INT64, PRIMARY KEY(id))", "CREATE REL TABLE R(FROM N TO N)",
            "CREATE (:N {id: 0}), (:N {id: 1})",
            "MATCH (a:N {id: 0}), (b:N {id: 1}) CREATE (a)-[:R]->(b), (a)-[:R]->(b), "
            "(b)-[:R]->(a), (b)-[:R]->(a)"},
        "MATCH (a:N {id: $id})-[:R*1..19]->(b:N) RETURN count(*)", "id", 0);
}

static const PhysicalOperator* findOperator(const PhysicalOperator* op, PhysicalOperatorType type) {
    if (op->getOperatorType() == type) {
        return op;
    }
    for (auto i = 0u; i < op->getNumChildren(); i++) {
        if (auto* found = findOperator(op->getChild(i), type)) {
            return found;
        }
    }
    return nullptr;
}

// These counts live on the heap, so the state is checked instead of the buffer pool.
TEST_F(ApiTest, ExecutionReleasesPackedFilteredCounts) {
    for (auto query : {"CREATE NODE TABLE P(id INT64, PRIMARY KEY(id))",
             "CREATE REL TABLE K(FROM P TO P)", "UNWIND range(0, 19) AS i CREATE (:P {id: i})",
             "MATCH (a:P), (b:P) WHERE b.id = (a.id + 4) % 20 CREATE (a)-[:K]->(b)",
             "CALL enable_packed_path_extend=true"}) {
        auto result = conn->query(query);
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    }
    auto prepared =
        conn->prepare("MATCH (a:P)-[:K]->(b:P) WHERE (a.id + b.id) % 10 = 0 RETURN a.id, count(*)");
    ASSERT_TRUE(prepared->isSuccess()) << prepared->getErrorMessage();
    for (auto run = 0; run < 2; run++) {
        auto result = conn->execute(prepared.get());
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        ASSERT_EQ((std::vector<std::string>{"13|1", "18|1", "3|1", "8|1"}),
            TestHelper::convertResultToString(*result));
        ASSERT_TRUE(cachedPlanExists(conn.get(), *prepared));
        const auto& manager = conn->getClientContext()->getCachedPreparedStatementManager();
        const auto& plan = manager.getCachedStatement(prepared->getName())->physicalPlanCache;
        auto* op =
            findOperator(plan->lastOperator.get(), PhysicalOperatorType::PACKED_FILTERED_COUNT);
        ASSERT_NE(op, nullptr);
        const auto& state = dynamic_cast<const PackedFilteredCount&>(*op).getSharedState();
        ASSERT_TRUE(state.counts.empty());
        ASSERT_EQ(state.counts.bucket_count(), decltype(state.counts)().bucket_count());
        ASSERT_EQ(state.finalizedCounts.capacity(), 0u);
    }
}

// The result of a cached plan stays readable while the same statement runs again. A guard: it
// passes without the release as well.
TEST_F(ApiTest, ResultOutlivesReleasedCachedPlan) {
    auto prepared = conn->prepare("UNWIND range(1, $n) AS x RETURN x ORDER BY x");
    ASSERT_TRUE(prepared->isSuccess()) << prepared->getErrorMessage();
    auto first = conn->execute(prepared.get(), std::make_pair(std::string("n"), int64_t{40000}));
    ASSERT_TRUE(first->isSuccess()) << first->getErrorMessage();
    auto second = conn->execute(prepared.get(), std::make_pair(std::string("n"), int64_t{3}));
    ASSERT_TRUE(second->isSuccess()) << second->getErrorMessage();
    int64_t sum = 0;
    while (first->hasNext()) {
        sum += first->getNext()->getValue(0)->getValue<int64_t>();
    }
    ASSERT_EQ(sum, int64_t{40000} * 40001 / 2);
    ASSERT_EQ(second->getNumTuples(), 3u);
}
