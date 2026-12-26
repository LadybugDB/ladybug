#include <algorithm>

#include "graph_test/private_graph_test.h"
#include "test_helper/test_helper.h"

using namespace lbug::common;

namespace lbug {
namespace testing {

static Value untypedNull() {
    return Value::createNullValue();
}

static Value listValue(LogicalType elementType, std::vector<Value> elements) {
    std::vector<std::unique_ptr<Value>> children;
    for (auto& element : elements) {
        children.push_back(element.copy());
    }
    return Value(LogicalType::LIST(std::move(elementType)), std::move(children));
}

static Value emptyList() {
    return listValue(LogicalType::ANY(), {});
}

static Value structValue(std::vector<std::pair<std::string, Value>> fields) {
    std::vector<StructField> structFields;
    std::vector<std::unique_ptr<Value>> children;
    for (auto& [name, value] : fields) {
        structFields.emplace_back(name, value.getDataType().copy());
        children.push_back(value.copy());
    }
    return Value(LogicalType::STRUCT(std::move(structFields)), std::move(children));
}

static bool hasCachedPlan(main::Connection& conn, const main::PreparedStatement& statement) {
    const auto& manager = conn.getClientContext()->getCachedPreparedStatementManager();
    return manager.containsStatement(statement.getName()) &&
           manager.getCachedStatement(statement.getName())->physicalPlanCache != nullptr;
}

// A parameter whose value holds a NULL or an empty LIST with no type, as a driver sends a dict
// with a None or a [] value.
class UntypedParameterTest : public EmptyDBTest {
protected:
    void SetUp() override {
        EmptyDBTest::SetUp();
        createDBAndConn();
        ASSERT_TRUE(conn->query("CREATE NODE TABLE Doc(filename STRING PRIMARY KEY, title STRING, "
                                "count INT64, day DATE, tags STRING[], sizes INT64[]);")
                        ->isSuccess());
        ASSERT_TRUE(conn->query("CREATE (:Doc {filename: 'a', title: 't', count: 1, day: "
                                "date('2020-01-01'), tags: ['x'], sizes: [1]}), (:Doc {filename: "
                                "'b', title: 'u', count: 2, day: date('2020-01-02'), tags: ['y'], "
                                "sizes: [2]});")
                        ->isSuccess());
    }

    // The rows of the result in order, or the error message.
    std::vector<std::string> run(main::PreparedStatement* statement, const std::string& name,
        Value value) {
        auto result = conn->execute(statement, std::make_pair(name, std::move(value)));
        if (!result->isSuccess()) {
            return {result->getErrorMessage()};
        }
        return TestHelper::convertResultToString(*result, true /* checkOutputOrder */);
    }

    std::vector<std::string> run(const std::string& query, const std::string& name, Value value) {
        return run(conn->prepare(query).get(), name, std::move(value));
    }

    using Rows = std::vector<std::string>;
};

TEST_F(UntypedParameterTest, ReturnValueWithUntypedParts) {
    auto doc = structValue({{"a", Value((int64_t)1)}, {"title", untypedNull()}});
    ASSERT_EQ((Rows{"{a: 1, title: }|STRUCT(a INT64, title STRING)"}),
        run("RETURN $p, typeof($p)", "p", doc));
    ASSERT_EQ((Rows{"|1"}), run("RETURN $p.title, $p.a", "p", doc));
    ASSERT_EQ((Rows{"{tags: []}"}), run("RETURN $p", "p", structValue({{"tags", emptyList()}})));
    ASSERT_EQ((Rows{"[]|STRING[]"}),
        run("RETURN $p, typeof($p)", "p", listValue(LogicalType::ANY(), {untypedNull()})));
    ASSERT_EQ((Rows{"[]|STRING[]"}), run("RETURN $p, typeof($p)", "p", emptyList()));
    auto row = structValue({{"a", untypedNull()}});
    ASSERT_EQ((Rows{"[{a: },{a: }]"}),
        run("RETURN $p", "p", listValue(row.getDataType().copy(), {row, row})));
    ASSERT_EQ((Rows{"{x: , y: 1}|"}),
        run("RETURN $p.inner, $p.inner.x", "p",
            structValue(
                {{"inner", structValue({{"x", untypedNull()}, {"y", Value((int64_t)1)}})}})));
}

TEST_F(UntypedParameterTest, UntypedFieldTakesTheTypeItsReaderAsksFor) {
    auto doc = structValue({{"f", Value("a")}, {"title", untypedNull()}, {"count", untypedNull()},
        {"day", untypedNull()}, {"tags", emptyList()},
        {"sizes", listValue(LogicalType::ANY(), {untypedNull()})}});
    ASSERT_EQ((Rows{"|||[]|[]"}),
        run("MATCH (n:Doc {filename: $p.f}) SET n.title = $p.title, n.count = $p.count, n.day = "
            "$p.day, n.tags = $p.tags, n.sizes = $p.sizes RETURN n.title, n.count, n.day, "
            "n.tags, n.sizes",
            "p", doc));
    ASSERT_EQ((Rows{"a||||[]|[]", "b|u|2|2020-01-02|[y]|[2]"}),
        TestHelper::convertResultToString(*conn->query(
            "MATCH (n:Doc) RETURN n.filename, n.title, n.count, n.day, n.tags, n.sizes ORDER BY "
            "n.filename")));
    ASSERT_EQ((Rows{"c||"}), run("CREATE (n:Doc {filename: 'c', count: $p.count, day: $p.day}) "
                                 "RETURN n.filename, n.count, n.day",
                                 "p", doc));
    ASSERT_EQ((Rows{"|INT64|{f: a, title: , count: , day: , tags: [], sizes: []}"}),
        run("RETURN $p.count + 1, typeof($p.count), $p", "p", doc));
    ASSERT_EQ((Rows{"{f: a, title: , count: , day: , tags: [], sizes: []}|"}),
        run("RETURN $p, $p.count + 1", "p", doc));
    ASSERT_EQ((Rows{"|DOUBLE"}),
        run("RETURN $p.inner.x + 1.5, typeof($p.inner.x)", "p",
            structValue({{"inner", structValue({{"x", untypedNull()}})}})));
    ASSERT_EQ((Rows{"3"}),
        run("MATCH (n:Doc) WHERE n.count = $p.count OR $p.count IS NULL RETURN count(*)", "p",
            doc));
    ASSERT_EQ((Rows{"0"}),
        run("MATCH (n:Doc) WHERE n.count IN $p.sizes RETURN count(*)", "p", doc));
    ASSERT_EQ((Rows{"0"}), run("RETURN size($p.tags)", "p", doc));
    // One field read as two types.
    ASSERT_EQ((Rows{"Binder exception: Cannot change parameter expression data type from STRUCT(b "
                    "STRING) to STRUCT(b INT64)."}),
        run("RETURN substring($p.b, $p.b, 1)", "p", structValue({{"b", untypedNull()}})));
}

TEST_F(UntypedParameterTest, FunctionsReadUntypedPartsAsString) {
    auto doc = structValue({{"a", Value((int64_t)1)}, {"b", untypedNull()}});
    ASSERT_EQ((Rows{"[{a: 1, b: }]|STRUCT(a INT64, b STRING)[]"}),
        run("RETURN [$p], typeof([$p])", "p", doc));
    ASSERT_EQ((Rows{"{x: {a: 1, b: }}"}), run("RETURN {x: $p}", "p", doc));
    ASSERT_EQ((Rows{"[{a: 1, b: }]|0"}), run("RETURN collect($p), count($p.b)", "p", doc));
    ASSERT_EQ((Rows{"{a: 1, b: }"}),
        run("RETURN CASE WHEN $p.a = 1 THEN $p ELSE NULL END", "p", doc));
    ASSERT_EQ((Rows{"x"}), run("RETURN concat($p.b, 'x')", "p", doc));
    ASSERT_EQ((Rows{"[]"}), run("RETURN list_transform($p, x -> upper(x))", "p", emptyList()));
}

// IS NULL reads a field of any type, so it leaves the type to the other reads.
TEST_F(UntypedParameterTest, NullCheckDoesNotTypeAField) {
    auto doc = structValue({{"count", untypedNull()}, {"tags", emptyList()}});
    ASSERT_EQ((Rows{"True||STRUCT(count INT64, tags STRING[])"}),
        run("RETURN $p.count IS NULL, $p.count + 1, typeof($p)", "p", doc));
    ASSERT_EQ((Rows{"0"}),
        run("RETURN CASE WHEN $p.count IS NULL THEN 0 ELSE $p.count END", "p", doc));
    ASSERT_EQ((Rows{"2"}),
        run("MATCH (n:Doc) WHERE $p.count IS NULL OR n.count = $p.count RETURN count(*)", "p",
            doc));
    ASSERT_EQ((Rows{"True|False|True|STRUCT(count STRING, tags STRING[])"}),
        run("RETURN $p.count IS NULL, $p.tags IS NULL, $p.tags IS NOT NULL, typeof($p)", "p", doc));
    ASSERT_EQ((Rows{"False"}), run("WITH $p AS q RETURN q.tags IS NULL", "p", doc));
    ASSERT_EQ((Rows{"0"}), run("RETURN COUNT { MATCH (n:Doc) WHERE $p.tags IS NULL }", "p", doc));
    ASSERT_EQ((Rows{"True"}), run("RETURN $p.inner.x IS NULL", "p",
                                  structValue({{"inner", structValue({{"x", untypedNull()}})}})));
}

TEST_F(UntypedParameterTest, ComparisonReadsUntypedPartsAsString) {
    auto doc = structValue({{"tags", emptyList()}});
    ASSERT_EQ((Rows{"True|True|STRUCT(tags STRING[])"}),
        run("RETURN $p.tags = $p.tags, $p.tags = [], typeof($p)", "p", doc));
    ASSERT_EQ((Rows{"True"}),
        run("RETURN $p = $p", "p", listValue(LogicalType::ANY(), {untypedNull()})));
}

TEST_F(UntypedParameterTest, EmptyListTakesTheTypeItsReaderAsksFor) {
    ASSERT_EQ((Rows{"0"}),
        run("MATCH (n:Doc) WHERE n.count IN $p RETURN count(*)", "p", emptyList()));
    ASSERT_EQ((Rows{"[1]"}), run("RETURN list_append($p, 1)", "p", emptyList()));
    ASSERT_EQ((Rows{"[]"}),
        run("MATCH (n:Doc {filename: 'a'}) SET n.sizes = $p RETURN n.sizes", "p", emptyList()));
    ASSERT_EQ((Rows{"0"}), run("RETURN size($p)", "p", emptyList()));
}

// A statement bound for a value with untyped parts is bound again for a value that types them,
// and the other way around.
TEST_F(UntypedParameterTest, PreparedStatementWithChangingParts) {
    auto statement = conn->prepare("MATCH (n:Doc {filename: 'a'}) SET n.count = $p.count, n.title "
                                   "= $p.title RETURN n.count, n.title, $p");
    auto doc = [](Value count, Value title) {
        return structValue({{"count", std::move(count)}, {"title", std::move(title)}});
    };
    ASSERT_EQ((Rows{"||{count: , title: }"}),
        run(statement.get(), "p", doc(untypedNull(), untypedNull())));
    // The plan bound for the untyped fields is the one a value of the types they took reuses.
    ASSERT_TRUE(hasCachedPlan(*conn, *statement));
    ASSERT_EQ((Rows{"5|x|{count: 5, title: x}"}),
        run(statement.get(), "p", doc(Value((int64_t)5), Value("x"))));
    ASSERT_EQ((Rows{"|y|{count: , title: y}"}),
        run(statement.get(), "p", doc(untypedNull(), Value("y"))));
    ASSERT_EQ((Rows{"6||{count: 6, title: }"}),
        run(statement.get(), "p", doc(Value((int64_t)6), untypedNull())));
    ASSERT_EQ((Rows{"7|z|{count: 7, title: z}"}),
        run(statement.get(), "p", doc(Value((int64_t)7), Value("z"))));
    ASSERT_EQ((Rows{"Binder exception: Expression STRUCT_EXTRACT($p,count) has data type STRING "
                    "but expected INT64. Implicit cast is not supported."}),
        run(statement.get(), "p", doc(Value("bad"), Value("z"))));
}

TEST_F(UntypedParameterTest, UnwindRowsWithUntypedFields) {
    auto row = [](const char* filename, Value count) {
        return structValue(
            {{"f", Value(filename)}, {"count", std::move(count)}, {"tags", emptyList()}});
    };
    auto rowType = [](LogicalType countType) {
        std::vector<StructField> fields;
        fields.emplace_back("f", LogicalType::STRING());
        fields.emplace_back("count", std::move(countType));
        fields.emplace_back("tags", LogicalType::LIST(LogicalType::ANY()));
        return LogicalType::STRUCT(std::move(fields));
    };
    auto untypedRows =
        listValue(rowType(LogicalType::ANY()), {row("a", untypedNull()), row("b", untypedNull())});
    auto statement =
        conn->prepare("UNWIND $rows AS row MATCH (n:Doc {filename: row.f}) SET n.count = "
                      "row.count, n.tags = row.tags RETURN n.filename, n.count, n.tags, row");
    ASSERT_EQ((Rows{"a||[]|{f: a, count: , tags: []}", "b||[]|{f: b, count: , tags: []}"}),
        run(statement.get(), "rows", untypedRows));
    ASSERT_EQ((Rows{"a|5|[]|{f: a, count: 5, tags: []}", "b||[]|{f: b, count: , tags: []}"}),
        run(statement.get(), "rows",
            listValue(rowType(LogicalType::INT64()),
                {row("a", Value((int64_t)5)),
                    row("b", Value::createNullValue(LogicalType::INT64()))})));
    ASSERT_EQ((Rows{"a||[]|{f: a, count: , tags: []}", "b||[]|{f: b, count: , tags: []}"}),
        run(statement.get(), "rows", untypedRows));

    ASSERT_EQ((Rows{"STRUCT(f STRING, count STRING, tags STRING[])",
                  "STRUCT(f STRING, count STRING, tags STRING[])"}),
        run("UNWIND $rows AS row RETURN typeof(row)", "rows", untypedRows));
    ASSERT_EQ((Rows{"|{f: a, count: , tags: []}", "|{f: b, count: , tags: []}"}),
        run("UNWIND $rows AS row RETURN row.count + 1, row", "rows", untypedRows));
    ASSERT_EQ((Rows{"{f: b, count: , tags: []}", "{f: a, count: , tags: []}"}),
        run("UNWIND $rows AS row RETURN row ORDER BY row.count, row.f DESC", "rows", untypedRows));
    ASSERT_EQ((Rows{"a|", "b|"}),
        run("UNWIND $rows AS row WITH row WHERE row.count IS NULL RETURN row.f, row.count", "rows",
            untypedRows));
    ASSERT_EQ((Rows{"a|0|False", "b|0|False"}),
        run("UNWIND $rows AS row RETURN row.f, CASE WHEN row.count IS NULL THEN 0 ELSE row.count "
            "END, row.tags IS NULL",
            "rows", untypedRows));
    ASSERT_EQ((Rows{"a|True", "b|True"}),
        run("UNWIND $rows AS row WITH row WHERE row.tags = [] RETURN row.f, row.tags = row.tags",
            "rows", untypedRows));
    // One field read as two types.
    auto twoTypes = conn->prepare("UNWIND $rows AS row RETURN left(row.count, row.count)");
    ASSERT_EQ((Rows{"Binder exception: Cannot change variable expression data type from STRUCT(f "
                    "STRING, count STRING, tags ANY[]) to STRUCT(f STRING, count INT64, tags "
                    "ANY[])."}),
        run(twoTypes.get(), "rows", untypedRows));
    ASSERT_EQ((Rows{"5", ""}),
        run(twoTypes.get(), "rows",
            listValue(rowType(LogicalType::INT64()),
                {row("a", Value((int64_t)5)),
                    row("b", Value::createNullValue(LogicalType::INT64()))})));
    auto unionRows = run("UNWIND $rows AS row RETURN row.count + 1 AS x UNION ALL UNWIND $rows AS "
                         "row RETURN size(row.f) AS x",
        "rows", untypedRows);
    std::sort(unionRows.begin(), unionRows.end());
    ASSERT_EQ((Rows{"", "", "1", "1"}), unionRows);
    ASSERT_EQ((Rows{""}), run("WITH $rows AS rs UNWIND rs AS row RETURN DISTINCT row.count + 1",
                              "rows", untypedRows));
}

// Guard: a repeated item of a union's first branch is given its own column only once its type is
// known, so a parameter with untyped parts still binds.
TEST_F(UntypedParameterTest, UnionFirstBranchRepeatsUntypedParameter) {
    auto query = "RETURN $p AS a, $p AS b UNION ALL RETURN $p AS a, $p AS b";
    ASSERT_EQ((Rows{"[]|[]", "[]|[]"}), run(query, "p", emptyList()));
    ASSERT_EQ((Rows{"|", "|"}), run(query, "p", untypedNull()));
    auto statement = conn->prepare(query);
    ASSERT_EQ((Rows{"{a: 1, title: }|{a: 1, title: }", "{a: 1, title: }|{a: 1, title: }"}),
        run(statement.get(), "p",
            structValue({{"a", Value((int64_t)1)}, {"title", untypedNull()}})));
    ASSERT_EQ((Rows{"{a: 3, title: t}|{a: 3, title: t}", "{a: 3, title: t}|{a: 3, title: t}"}),
        run(statement.get(), "p", structValue({{"a", Value((int64_t)3)}, {"title", Value("t")}})));
    auto row = structValue({{"f", Value("a")}, {"tags", emptyList()}});
    ASSERT_EQ((Rows{"{f: a, tags: []}|{f: a, tags: []}", "{f: a, tags: []}|{f: a, tags: []}"}),
        run("UNWIND $rows AS row RETURN row AS a, row AS b UNION ALL UNWIND $rows AS row RETURN "
            "row AS a, row AS b",
            "rows", listValue(row.getDataType().copy(), {row})));
}

} // namespace testing
} // namespace lbug
