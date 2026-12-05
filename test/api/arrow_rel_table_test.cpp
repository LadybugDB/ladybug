#include <memory>
#include <numeric>
#include <string>
#include <tuple>
#include <vector>

#include "arrow_test_utils.h"
#include "common/arrow/arrow.h"
#include "graph_test/private_graph_test.h"
#include "gtest/gtest.h"
#include "storage/table/arrow_table_support.h"
#include "test_helper/test_helper.h"

using namespace lbug;

namespace {

constexpr int32_t DATE_2019_01_01 = 17897;
constexpr int32_t DATE_2020_01_01 = 18262;
constexpr int32_t DATE_2021_01_01 = 18628;
constexpr int32_t DATE_2022_01_01 = 18993;
constexpr int32_t DATE_2023_01_01 = 19358;
constexpr int32_t DATE_2024_01_01 = 19723;

struct PersonRow {
    int64_t id;
    const char* name;
    int64_t age;
    int32_t joinDate;
    std::vector<int64_t> scores;
};

struct CityRow {
    int64_t id;
    const char* name;
    int64_t population;
    int32_t founded;
    std::vector<int64_t> tags;
};

struct KnowsRow {
    int64_t from;
    int64_t to;
    int64_t weight;
    const char* label;
    int32_t since;
    std::vector<int64_t> hops;
};

struct LivesInRow {
    int64_t from;
    int64_t to;
    int32_t since;
    std::vector<int64_t> importance;
};

const std::vector<PersonRow>& getComplexPersonBatch0() {
    static const std::vector<PersonRow> rows = {{1, "Alice", 25, DATE_2020_01_01, {100, 200}},
        {2, "Bob", 30, DATE_2021_01_01, {300}}, {3, "Carol", 40, DATE_2022_01_01, {100, 200, 300}}};
    return rows;
}

const std::vector<PersonRow>& getComplexPersonBatch1() {
    static const std::vector<PersonRow> rows = {{4, "Dave", 50, DATE_2023_01_01, {400, 500}},
        {5, "Eve", 35, DATE_2024_01_01, {100}}};
    return rows;
}

const std::vector<CityRow>& getCityBatch0() {
    static const std::vector<CityRow> rows = {{500, "Guelph", 75000, DATE_2022_01_01, {1}},
        {600, "Kitchener", 200000, DATE_2021_01_01, {2, 3}}};
    return rows;
}

const std::vector<CityRow>& getCityBatch1() {
    static const std::vector<CityRow> rows = {{700, "Waterloo", 150000, DATE_2020_01_01, {1, 2}}};
    return rows;
}

const std::vector<KnowsRow>& getKnowsBatch0() {
    static const std::vector<KnowsRow> rows = {{1, 2, 10, "friend", DATE_2020_01_01, {1}},
        {1, 3, 20, "colleague", DATE_2021_01_01, {1, 2}},
        {2, 3, 30, "friend", DATE_2022_01_01, {1}}};
    return rows;
}

const std::vector<KnowsRow>& getKnowsBatch1() {
    static const std::vector<KnowsRow> rows = {{2, 4, 40, "mentor", DATE_2019_01_01, {2, 3}},
        {3, 5, 15, "friend", DATE_2023_01_01, {1}}};
    return rows;
}

const std::vector<LivesInRow>& getLivesInBatch0() {
    static const std::vector<LivesInRow> rows = {{1, 700, DATE_2020_01_01, {1}},
        {2, 700, DATE_2021_01_01, {1, 2}}};
    return rows;
}

const std::vector<LivesInRow>& getLivesInBatch1() {
    static const std::vector<LivesInRow> rows = {{3, 600, DATE_2022_01_01, {2}},
        {4, 500, DATE_2019_01_01, {3}}};
    return rows;
}

ArrowSchemaWrapper makeComplexPersonSchema() {
    ArrowSchemaWrapper schema;
    createStructSchema(&schema, 5);
    createSchema<int64_t>(schema.children[0], "id");
    createSchema<std::string>(schema.children[1], "name");
    createSchema<int64_t>(schema.children[2], "age");
    createDateSchema(schema.children[3], "join_date");
    createListInt64Schema(schema.children[4], "scores");
    return schema;
}

ArrowSchemaWrapper makeCitySchema() {
    ArrowSchemaWrapper schema;
    createStructSchema(&schema, 5);
    createSchema<int64_t>(schema.children[0], "id");
    createSchema<std::string>(schema.children[1], "name");
    createSchema<int64_t>(schema.children[2], "population");
    createDateSchema(schema.children[3], "founded");
    createListInt64Schema(schema.children[4], "tags");
    return schema;
}

ArrowSchemaWrapper makeKnowsSchema() {
    ArrowSchemaWrapper schema;
    createStructSchema(&schema, 6);
    createSchema<int64_t>(schema.children[0], "from");
    createSchema<int64_t>(schema.children[1], "to");
    createSchema<int64_t>(schema.children[2], "weight");
    createSchema<std::string>(schema.children[3], "label");
    createDateSchema(schema.children[4], "since");
    createListInt64Schema(schema.children[5], "hops");
    return schema;
}

ArrowSchemaWrapper makeLivesInSchema() {
    ArrowSchemaWrapper schema;
    createStructSchema(&schema, 4);
    createSchema<int64_t>(schema.children[0], "from");
    createSchema<int64_t>(schema.children[1], "to");
    createDateSchema(schema.children[2], "since");
    createListInt64Schema(schema.children[3], "importance");
    return schema;
}

ArrowArrayWrapper makePersonBatch(const std::vector<PersonRow>& rows) {
    std::vector<int64_t> ids;
    std::vector<std::string> names;
    std::vector<int64_t> ages;
    std::vector<int32_t> joinDates;
    std::vector<std::vector<int64_t>> scores;
    for (const auto& row : rows) {
        ids.push_back(row.id);
        names.emplace_back(row.name);
        ages.push_back(row.age);
        joinDates.push_back(row.joinDate);
        scores.push_back(row.scores);
    }
    return createStructArray(static_cast<int64_t>(rows.size()),
        {[&](ArrowArray* array) { createInt64Array(array, ids); },
            [&](ArrowArray* array) { createStringArray(array, names); },
            [&](ArrowArray* array) { createInt64Array(array, ages); },
            [&](ArrowArray* array) { createDateArray(array, joinDates); },
            [&](ArrowArray* array) { createListInt64Array(array, scores); }});
}

ArrowArrayWrapper makeCityBatch(const std::vector<CityRow>& rows) {
    std::vector<int64_t> ids;
    std::vector<std::string> names;
    std::vector<int64_t> populations;
    std::vector<int32_t> founded;
    std::vector<std::vector<int64_t>> tags;
    for (const auto& row : rows) {
        ids.push_back(row.id);
        names.emplace_back(row.name);
        populations.push_back(row.population);
        founded.push_back(row.founded);
        tags.push_back(row.tags);
    }
    return createStructArray(static_cast<int64_t>(rows.size()),
        {[&](ArrowArray* array) { createInt64Array(array, ids); },
            [&](ArrowArray* array) { createStringArray(array, names); },
            [&](ArrowArray* array) { createInt64Array(array, populations); },
            [&](ArrowArray* array) { createDateArray(array, founded); },
            [&](ArrowArray* array) { createListInt64Array(array, tags); }});
}

ArrowArrayWrapper makeKnowsBatch(const std::vector<KnowsRow>& rows) {
    std::vector<int64_t> from;
    std::vector<int64_t> to;
    std::vector<int64_t> weights;
    std::vector<std::string> labels;
    std::vector<int32_t> since;
    std::vector<std::vector<int64_t>> hops;
    for (const auto& row : rows) {
        from.push_back(row.from);
        to.push_back(row.to);
        weights.push_back(row.weight);
        labels.emplace_back(row.label);
        since.push_back(row.since);
        hops.push_back(row.hops);
    }
    return createStructArray(static_cast<int64_t>(rows.size()),
        {[&](ArrowArray* array) { createInt64Array(array, from); },
            [&](ArrowArray* array) { createInt64Array(array, to); },
            [&](ArrowArray* array) { createInt64Array(array, weights); },
            [&](ArrowArray* array) { createStringArray(array, labels); },
            [&](ArrowArray* array) { createDateArray(array, since); },
            [&](ArrowArray* array) { createListInt64Array(array, hops); }});
}

ArrowArrayWrapper makeLivesInBatch(const std::vector<LivesInRow>& rows) {
    std::vector<int64_t> from;
    std::vector<int64_t> to;
    std::vector<int32_t> since;
    std::vector<std::vector<int64_t>> importance;
    for (const auto& row : rows) {
        from.push_back(row.from);
        to.push_back(row.to);
        since.push_back(row.since);
        importance.push_back(row.importance);
    }
    return createStructArray(static_cast<int64_t>(rows.size()),
        {[&](ArrowArray* array) { createInt64Array(array, from); },
            [&](ArrowArray* array) { createInt64Array(array, to); },
            [&](ArrowArray* array) { createDateArray(array, since); },
            [&](ArrowArray* array) { createListInt64Array(array, importance); }});
}

static void createArrowPersonTable(main::Connection& connection) {
    std::vector<int64_t> ids = {1, 2, 3};
    std::vector<std::string> names = {"Alice", "Bob", "Carol"};

    ArrowSchemaWrapper schema;
    createStructSchema(&schema, 2);
    createSchema<int64_t>(schema.children[0], "id");
    createSchema<std::string>(schema.children[1], "name");

    std::vector<ArrowArrayWrapper> arrays;
    arrays.push_back(createStructArray(ids.size(),
        {[&](ArrowArray* array) { createInt64Array(array, ids); },
            [&](ArrowArray* array) { createStringArray(array, names); }}));

    auto result = ArrowTableSupport::createViewFromArrowTable(connection, "arrow_rel_person",
        std::move(schema), std::move(arrays));
    ASSERT_TRUE(result.queryResult->isSuccess()) << result.queryResult->getErrorMessage();
}

static void createNativePersonTable(main::Connection& connection) {
    auto result = connection.query(
        "CREATE NODE TABLE arrow_rel_person(id INT64, name STRING, PRIMARY KEY(id));"
        "CREATE (:arrow_rel_person {id: 1, name: 'Alice'});"
        "CREATE (:arrow_rel_person {id: 2, name: 'Bob'});"
        "CREATE (:arrow_rel_person {id: 3, name: 'Carol'});");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
}

static void createArrowKnowsTable(main::Connection& connection) {
    std::vector<int64_t> from = {1, 1, 2};
    std::vector<int64_t> to = {2, 3, 3};
    std::vector<int64_t> weight = {10, 20, 30};

    ArrowSchemaWrapper schema;
    createStructSchema(&schema, 3);
    createSchema<int64_t>(schema.children[0], "from");
    createSchema<int64_t>(schema.children[1], "to");
    createSchema<int64_t>(schema.children[2], "weight");

    std::vector<ArrowArrayWrapper> arrays;
    arrays.push_back(createStructArray(from.size(),
        {[&](ArrowArray* array) { createInt64Array(array, from); },
            [&](ArrowArray* array) { createInt64Array(array, to); },
            [&](ArrowArray* array) { createInt64Array(array, weight); }}));

    auto result = ArrowTableSupport::createRelTableFromArrowTable(connection, "arrow_rel_knows",
        "arrow_rel_person", "arrow_rel_person", std::move(schema), std::move(arrays));
    ASSERT_TRUE(result.queryResult->isSuccess()) << result.queryResult->getErrorMessage();
}

void createComplexArrowPersonTable(main::Connection& connection,
    const std::string& tableName = "person") {
    auto schema = makeComplexPersonSchema();
    std::vector<ArrowArrayWrapper> arrays;
    arrays.push_back(makePersonBatch(getComplexPersonBatch0()));
    arrays.push_back(makePersonBatch(getComplexPersonBatch1()));
    auto result = ArrowTableSupport::createViewFromArrowTable(connection, tableName,
        std::move(schema), std::move(arrays));
    ASSERT_TRUE(result.queryResult->isSuccess()) << result.queryResult->getErrorMessage();
}

void createComplexArrowKnowsTable(main::Connection& connection,
    const std::string& tableName = "knows", const std::string& srcTableName = "person",
    const std::string& dstTableName = "person") {
    auto schema = makeKnowsSchema();
    std::vector<ArrowArrayWrapper> arrays;
    arrays.push_back(makeKnowsBatch(getKnowsBatch0()));
    arrays.push_back(makeKnowsBatch(getKnowsBatch1()));
    auto result = ArrowTableSupport::createRelTableFromArrowTable(connection, tableName,
        srcTableName, dstTableName, std::move(schema), std::move(arrays));
    ASSERT_TRUE(result.queryResult->isSuccess()) << result.queryResult->getErrorMessage();
}

void createComplexArrowCityTable(main::Connection& connection,
    const std::string& tableName = "city") {
    auto schema = makeCitySchema();
    std::vector<ArrowArrayWrapper> arrays;
    arrays.push_back(makeCityBatch(getCityBatch0()));
    arrays.push_back(makeCityBatch(getCityBatch1()));
    auto result = ArrowTableSupport::createViewFromArrowTable(connection, tableName,
        std::move(schema), std::move(arrays));
    ASSERT_TRUE(result.queryResult->isSuccess()) << result.queryResult->getErrorMessage();
}

void createComplexArrowLivesInTable(main::Connection& connection,
    const std::string& tableName = "livesin", const std::string& srcTableName = "person",
    const std::string& dstTableName = "city") {
    auto schema = makeLivesInSchema();
    std::vector<ArrowArrayWrapper> arrays;
    arrays.push_back(makeLivesInBatch(getLivesInBatch0()));
    arrays.push_back(makeLivesInBatch(getLivesInBatch1()));
    auto result = ArrowTableSupport::createRelTableFromArrowTable(connection, tableName,
        srcTableName, dstTableName, std::move(schema), std::move(arrays));
    ASSERT_TRUE(result.queryResult->isSuccess()) << result.queryResult->getErrorMessage();
}

void createComplexNativePersonTable(main::Connection& connection,
    const std::string& tableName = "person") {
    auto result =
        connection.query("CREATE NODE TABLE " + tableName +
                         "(id INT64, name STRING, age INT64, join_date DATE, "
                         "scores INT64[], PRIMARY KEY(id));"
                         "CREATE (:" +
                         tableName +
                         " {id: 1, name: 'Alice', age: 25, join_date: date('2020-01-01'), "
                         "scores: [100, 200]});"
                         "CREATE (:" +
                         tableName +
                         " {id: 2, name: 'Bob', age: 30, join_date: date('2021-01-01'), "
                         "scores: [300]});"
                         "CREATE (:" +
                         tableName +
                         " {id: 3, name: 'Carol', age: 40, join_date: date('2022-01-01'), "
                         "scores: [100, 200, 300]});"
                         "CREATE (:" +
                         tableName +
                         " {id: 4, name: 'Dave', age: 50, join_date: date('2023-01-01'), "
                         "scores: [400, 500]});"
                         "CREATE (:" +
                         tableName +
                         " {id: 5, name: 'Eve', age: 35, join_date: date('2024-01-01'), "
                         "scores: [100]});");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
}

void createLargeBatchComplexGraph(main::Connection& connection) {
    constexpr int64_t NUM_NODES = 2050;
    constexpr int64_t NUM_EDGES = 2049;
    constexpr int64_t NODE_SPLIT = 1025;
    constexpr int64_t EDGE_SPLIT = 1025;

    {
        auto schema = makeComplexPersonSchema();
        std::vector<PersonRow> batch0;
        std::vector<PersonRow> batch1;
        for (int64_t i = 0; i < NUM_NODES; ++i) {
            auto row = PersonRow{i, "Person", 20 + (i % 40),
                DATE_2020_01_01 + static_cast<int32_t>(i % 5), {i, i + 1}};
            if (i < NODE_SPLIT) {
                batch0.push_back(row);
            } else {
                batch1.push_back(row);
            }
        }
        std::vector<ArrowArrayWrapper> arrays;
        arrays.push_back(makePersonBatch(batch0));
        arrays.push_back(makePersonBatch(batch1));
        auto result = ArrowTableSupport::createViewFromArrowTable(connection, "lb_person",
            std::move(schema), std::move(arrays));
        ASSERT_TRUE(result.queryResult->isSuccess()) << result.queryResult->getErrorMessage();
    }

    {
        auto schema = makeKnowsSchema();
        std::vector<KnowsRow> batch0;
        std::vector<KnowsRow> batch1;
        for (int64_t i = 0; i < NUM_EDGES; ++i) {
            KnowsRow row{i, i + 1, i, i < 3 ? "first3" : "rest",
                i < 5 ? DATE_2020_01_01 : DATE_2021_01_01, {i % 3}};
            if (i < EDGE_SPLIT) {
                batch0.push_back(row);
            } else {
                batch1.push_back(row);
            }
        }
        std::vector<ArrowArrayWrapper> arrays;
        arrays.push_back(makeKnowsBatch(batch0));
        arrays.push_back(makeKnowsBatch(batch1));
        auto result = ArrowTableSupport::createRelTableFromArrowTable(connection, "lb_chain",
            "lb_person", "lb_person", std::move(schema), std::move(arrays));
        ASSERT_TRUE(result.queryResult->isSuccess()) << result.queryResult->getErrorMessage();
    }
}

} // namespace

class ArrowRelTableTest : public lbug::testing::EmptyDBTest {
protected:
    void SetUp() override {
        EmptyDBTest::SetUp();
        createDBAndConn();
    }
};

TEST_F(ArrowRelTableTest, ScanArrowRelTableOverArrowNodeTable) {
    createArrowPersonTable(*conn);
    createArrowKnowsTable(*conn);

    auto countResult = conn->query(
        "MATCH (:arrow_rel_person)-[:arrow_rel_knows]->(:arrow_rel_person) RETURN count(*)");
    ASSERT_TRUE(countResult->isSuccess()) << countResult->getErrorMessage();
    ASSERT_EQ(countResult->getNext()->getValue(0)->getValue<int64_t>(), 3);

    auto sumResult = conn->query(
        "MATCH (:arrow_rel_person)-[e:arrow_rel_knows]->(:arrow_rel_person) RETURN sum(e.weight)");
    ASSERT_TRUE(sumResult->isSuccess()) << sumResult->getErrorMessage();
    ASSERT_EQ(sumResult->getNext()->getValue(0)->getValue<common::int128_t>(), 60);
}

TEST_F(ArrowRelTableTest, ScanArrowRelTableOverNativeNodeTable) {
    createNativePersonTable(*conn);
    createArrowKnowsTable(*conn);

    auto countResult = conn->query(
        "MATCH (:arrow_rel_person)-[:arrow_rel_knows]->(:arrow_rel_person) RETURN count(*)");
    ASSERT_TRUE(countResult->isSuccess()) << countResult->getErrorMessage();
    ASSERT_EQ(countResult->getNext()->getValue(0)->getValue<int64_t>(), 3);

    auto sumResult = conn->query(
        "MATCH (:arrow_rel_person)-[e:arrow_rel_knows]->(:arrow_rel_person) RETURN sum(e.weight)");
    ASSERT_TRUE(sumResult->isSuccess()) << sumResult->getErrorMessage();
    ASSERT_EQ(sumResult->getNext()->getValue(0)->getValue<common::int128_t>(), 60);
}

// Regression test for https://github.com/LadybugDB/ladybug/issues/757:
// Arrow `createArrowRelTable` must accept a `FixedSizeBinary(16)` endpoint column
// carrying the `arrow.uuid` extension when the node table's primary key is UUID,
// since the physical 16-byte layout matches the UUID storage.
TEST_F(ArrowRelTableTest, ScanArrowRelTableOverNativeUuidNodeTable) {
    auto setupResult =
        conn->query("CREATE NODE TABLE nu(id UUID, name STRING, PRIMARY KEY(id));"
                    "CREATE (:nu {id: UUID('11111111-1111-1111-1111-111111111111'), name: 'a'});"
                    "CREATE (:nu {id: UUID('22222222-2222-2222-2222-222222222222'), name: 'b'});"
                    "CREATE (:nu {id: UUID('33333333-3333-3333-3333-333333333333'), name: 'c'});");
    ASSERT_TRUE(setupResult->isSuccess()) << setupResult->getErrorMessage();

    auto u1 = common::UUID::fromString("11111111-1111-1111-1111-111111111111");
    auto u2 = common::UUID::fromString("22222222-2222-2222-2222-222222222222");
    auto u3 = common::UUID::fromString("33333333-3333-3333-3333-333333333333");

    ArrowSchemaWrapper schema;
    createStructSchema(&schema, 3);
    createUuidSchema(schema.children[0], "from");
    createUuidSchema(schema.children[1], "to");
    createSchema<int64_t>(schema.children[2], "weight");

    std::vector<ArrowArrayWrapper> arrays;
    arrays.push_back(
        createStructArray(3, {[&](ArrowArray* a) { createUuidArray(a, {u1, u1, u2}); },
                                 [&](ArrowArray* a) { createUuidArray(a, {u2, u3, u3}); },
                                 [&](ArrowArray* a) { createInt64Array(a, {10, 20, 30}); }}));

    auto result = ArrowTableSupport::createRelTableFromArrowTable(*conn, "nu_knows", "nu", "nu",
        std::move(schema), std::move(arrays));
    ASSERT_TRUE(result.queryResult->isSuccess()) << result.queryResult->getErrorMessage();

    auto countResult = conn->query("MATCH (:nu)-[:nu_knows]->(:nu) RETURN count(*)");
    ASSERT_TRUE(countResult->isSuccess()) << countResult->getErrorMessage();
    ASSERT_EQ(countResult->getNext()->getValue(0)->getValue<int64_t>(), 3);

    auto sumResult = conn->query("MATCH (:nu)-[e:nu_knows]->(:nu) RETURN sum(e.weight)");
    ASSERT_TRUE(sumResult->isSuccess()) << sumResult->getErrorMessage();
    ASSERT_EQ(sumResult->getNext()->getValue(0)->getValue<common::int128_t>(), 60);

    auto namesResult = conn->query(
        "MATCH (a:nu)-[e:nu_knows]->(b:nu) RETURN a.name, b.name, e.weight ORDER BY e.weight");
    ASSERT_TRUE(namesResult->isSuccess()) << namesResult->getErrorMessage();
    const std::vector<std::tuple<std::string, std::string, int64_t>> expected = {{"a", "b", 10},
        {"a", "c", 20}, {"b", "c", 30}};
    for (const auto& [src, dst, weight] : expected) {
        ASSERT_TRUE(namesResult->hasNext());
        auto row = namesResult->getNext();
        ASSERT_EQ(row->getValue(0)->getValue<std::string>(), src);
        ASSERT_EQ(row->getValue(1)->getValue<std::string>(), dst);
        ASSERT_EQ(row->getValue(2)->getValue<int64_t>(), weight);
    }
    ASSERT_FALSE(namesResult->hasNext());
}

// Regression test for the byte-order conversion in scanArrowArrayUuid.
// The symmetric UUIDs in ScanArrowRelTableOverNativeUuidNodeTable
// (11111111-..., 22222222-..., 33333333-...) have all 16 bytes identical,
// so the 16-byte reversal in the read path is a no-op on them: the test
// would pass even if the byte order were wrong. This test uses asymmetric
// UUIDs (every byte differs) to actually exercise the byte-swap.
TEST_F(ArrowRelTableTest, ScanArrowRelTableWithAsymmetricUuidEndpoints) {
    auto setupResult =
        conn->query("CREATE NODE TABLE nu(id UUID, name STRING, PRIMARY KEY(id));"
                    "CREATE (:nu {id: UUID('01234567-89ab-cdef-0123-456789abcdef'), name: 'a'});"
                    "CREATE (:nu {id: UUID('fedcba98-7654-3210-fedc-ba9876543210'), name: 'b'});");
    ASSERT_TRUE(setupResult->isSuccess()) << setupResult->getErrorMessage();

    auto ua = common::UUID::fromString("01234567-89ab-cdef-0123-456789abcdef");
    auto ub = common::UUID::fromString("fedcba98-7654-3210-fedc-ba9876543210");

    ArrowSchemaWrapper schema;
    createStructSchema(&schema, 2);
    createUuidSchema(schema.children[0], "from");
    createUuidSchema(schema.children[1], "to");

    std::vector<ArrowArrayWrapper> arrays;
    arrays.push_back(createStructArray(1, {[&](ArrowArray* a) { createUuidArray(a, {ua}); },
                                              [&](ArrowArray* a) { createUuidArray(a, {ub}); }}));

    auto result = ArrowTableSupport::createRelTableFromArrowTable(*conn, "nu_knows", "nu", "nu",
        std::move(schema), std::move(arrays));
    ASSERT_TRUE(result.queryResult->isSuccess()) << result.queryResult->getErrorMessage();

    // The edge must land on the right two nodes. If scanArrowArrayUuid
    // reverses the bytes incorrectly, the UUID lookup misses and the
    // edge either fails to insert or hits the wrong node.
    auto namesResult = conn->query("MATCH (a:nu)-[:nu_knows]->(b:nu) RETURN a.name, b.name");
    ASSERT_TRUE(namesResult->isSuccess()) << namesResult->getErrorMessage();
    ASSERT_TRUE(namesResult->hasNext());
    auto row = namesResult->getNext();
    ASSERT_EQ(row->getValue(0)->getValue<std::string>(), "a");
    ASSERT_EQ(row->getValue(1)->getValue<std::string>(), "b");
    ASSERT_FALSE(namesResult->hasNext());

    // The UUIDs must round-trip exactly. If the byte order were off, the
    // read-back would return a different int128.
    auto idResult = conn->query("MATCH (a:nu {name: 'a'}), (b:nu {name: 'b'}) RETURN a.id, b.id");
    ASSERT_TRUE(idResult->isSuccess()) << idResult->getErrorMessage();
    ASSERT_TRUE(idResult->hasNext());
    auto idRow = idResult->getNext();
    ASSERT_EQ(idRow->getValue(0)->getValue<common::int128_t>(), ua);
    ASSERT_EQ(idRow->getValue(1)->getValue<common::int128_t>(), ub);
    ASSERT_FALSE(idResult->hasNext());
}

// Verify that the Arrow endpoint check still rejects a `FixedSizeBinary(16)`
// column WITHOUT the `arrow.uuid` extension when the PK is UUID. The accepted
// forms are an exact logical-type match and `FixedSizeBinary(16) + arrow.uuid`.
TEST_F(ArrowRelTableTest, RejectFixedSizeBinaryWithoutUuidExtensionForUuidPK) {
    auto setupResult =
        conn->query("CREATE NODE TABLE nu(id UUID, name STRING, PRIMARY KEY(id));"
                    "CREATE (:nu {id: UUID('11111111-1111-1111-1111-111111111111'), name: 'a'});");
    ASSERT_TRUE(setupResult->isSuccess()) << setupResult->getErrorMessage();

    auto u1 = common::UUID::fromString("11111111-1111-1111-1111-111111111111");

    ArrowSchemaWrapper schema;
    createStructSchema(&schema, 2);
    // FixedSizeBinary(16) WITHOUT the arrow.uuid extension. A bare `w:16` is
    // a BLOB in lbug's view, so it must not be accepted for a UUID PK.
    schema.children[0]->format = "w:16";
    schema.children[0]->name = "from";
    schema.children[0]->metadata = nullptr;
    schema.children[0]->flags = ARROW_FLAG_NULLABLE;
    schema.children[0]->n_children = 0;
    schema.children[0]->children = nullptr;
    schema.children[0]->dictionary = nullptr;
    schema.children[0]->release = [](ArrowSchema* s) { s->release = nullptr; };
    schema.children[0]->private_data = nullptr;
    schema.children[1]->format = "w:16";
    schema.children[1]->name = "to";
    schema.children[1]->metadata = nullptr;
    schema.children[1]->flags = ARROW_FLAG_NULLABLE;
    schema.children[1]->n_children = 0;
    schema.children[1]->children = nullptr;
    schema.children[1]->dictionary = nullptr;
    schema.children[1]->release = [](ArrowSchema* s) { s->release = nullptr; };
    schema.children[1]->private_data = nullptr;

    std::vector<ArrowArrayWrapper> arrays;
    arrays.push_back(createStructArray(1, {[&](ArrowArray* a) { createUuidArray(a, {u1}); },
                                              [&](ArrowArray* a) { createUuidArray(a, {u1}); }}));

    auto result = ArrowTableSupport::createRelTableFromArrowTable(*conn, "nu_knows", "nu", "nu",
        std::move(schema), std::move(arrays));
    ASSERT_FALSE(result.queryResult->isSuccess());
    ASSERT_NE(result.queryResult->getErrorMessage().find("not compatible with source node PK type"),
        std::string::npos)
        << result.queryResult->getErrorMessage();
}

TEST_F(ArrowRelTableTest, ScanMixedArrowAndNativeRelTables) {
    createArrowPersonTable(*conn);
    createArrowKnowsTable(*conn);

    auto createNativeTables =
        conn->query("CREATE NODE TABLE arrow_node_account(id INT64, PRIMARY KEY(id));"
                    "CREATE REL TABLE arrow_rel_transfer(FROM arrow_node_account TO "
                    "arrow_node_account);"
                    "CREATE (:arrow_node_account {id: 10})-[:arrow_rel_transfer]->"
                    "(:arrow_node_account {id: 20});");
    ASSERT_TRUE(createNativeTables->isSuccess()) << createNativeTables->getErrorMessage();

    auto result = conn->query("MATCH ()-[]->() RETURN count(*)");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 4);
}

TEST_F(ArrowRelTableTest, MultiBatchArrowRelTable) {
    createArrowPersonTable(*conn);

    ArrowSchemaWrapper schema;
    createStructSchema(&schema, 3);
    createSchema<int64_t>(schema.children[0], "from");
    createSchema<int64_t>(schema.children[1], "to");
    createSchema<int64_t>(schema.children[2], "weight");

    std::vector<ArrowArrayWrapper> arrays;
    arrays.push_back(
        createStructArray(2, {[](ArrowArray* a) { createInt64Array(a, {1, 1}); },
                                 [](ArrowArray* a) { createInt64Array(a, {2, 3}); },
                                 [](ArrowArray* a) { createInt64Array(a, {10, 20}); }}));
    arrays.push_back(createStructArray(1, {[](ArrowArray* a) { createInt64Array(a, {2}); },
                                              [](ArrowArray* a) { createInt64Array(a, {3}); },
                                              [](ArrowArray* a) { createInt64Array(a, {30}); }}));

    auto result = ArrowTableSupport::createRelTableFromArrowTable(*conn, "arrow_rel_knows",
        "arrow_rel_person", "arrow_rel_person", std::move(schema), std::move(arrays));
    ASSERT_TRUE(result.queryResult->isSuccess()) << result.queryResult->getErrorMessage();

    auto countResult = conn->query(
        "MATCH (:arrow_rel_person)-[:arrow_rel_knows]->(:arrow_rel_person) RETURN count(*)");
    ASSERT_TRUE(countResult->isSuccess()) << countResult->getErrorMessage();
    ASSERT_EQ(countResult->getNext()->getValue(0)->getValue<int64_t>(), 3);

    auto sumResult = conn->query(
        "MATCH (:arrow_rel_person)-[e:arrow_rel_knows]->(:arrow_rel_person) RETURN sum(e.weight)");
    ASSERT_TRUE(sumResult->isSuccess()) << sumResult->getErrorMessage();
    ASSERT_EQ(sumResult->getNext()->getValue(0)->getValue<common::int128_t>(), 60);
}

TEST_F(ArrowRelTableTest, MultiBatchArrowRelTableBwdScan) {
    createNativePersonTable(*conn);

    ArrowSchemaWrapper schema;
    createStructSchema(&schema, 3);
    createSchema<int64_t>(schema.children[0], "from");
    createSchema<int64_t>(schema.children[1], "to");
    createSchema<int64_t>(schema.children[2], "weight");

    std::vector<ArrowArrayWrapper> arrays;
    arrays.push_back(
        createStructArray(2, {[](ArrowArray* a) { createInt64Array(a, {1, 1}); },
                                 [](ArrowArray* a) { createInt64Array(a, {2, 3}); },
                                 [](ArrowArray* a) { createInt64Array(a, {10, 20}); }}));
    arrays.push_back(createStructArray(1, {[](ArrowArray* a) { createInt64Array(a, {2}); },
                                              [](ArrowArray* a) { createInt64Array(a, {3}); },
                                              [](ArrowArray* a) { createInt64Array(a, {30}); }}));

    auto result = ArrowTableSupport::createRelTableFromArrowTable(*conn, "arrow_rel_knows",
        "arrow_rel_person", "arrow_rel_person", std::move(schema), std::move(arrays));
    ASSERT_TRUE(result.queryResult->isSuccess()) << result.queryResult->getErrorMessage();

    auto countResult = conn->query(
        "MATCH (:arrow_rel_person)<-[:arrow_rel_knows]-(:arrow_rel_person) RETURN count(*)");
    ASSERT_TRUE(countResult->isSuccess()) << countResult->getErrorMessage();
    ASSERT_EQ(countResult->getNext()->getValue(0)->getValue<int64_t>(), 3);
}

// The second extend of a two-hop chain reads one b per first-hop edge, so the parallel edges 0->1
// and 1->3 repeat b in its batch of bound nodes. Every repeat must get its rows.
TEST_F(ArrowRelTableTest, TwoHopServesRepeatedBoundNodes) {
    {
        ArrowSchemaWrapper schema;
        createStructSchema(&schema, 1);
        createSchema<int64_t>(schema.children[0], "id");
        std::vector<int64_t> ids = {0, 1, 2, 3};
        std::vector<ArrowArrayWrapper> batches;
        batches.push_back(createStructArray(4, {[&](ArrowArray* a) { createInt64Array(a, ids); }}));
        auto r = ArrowTableSupport::createViewFromArrowTable(*conn, "rb_node", std::move(schema),
            std::move(batches));
        ASSERT_TRUE(r.queryResult->isSuccess()) << r.queryResult->getErrorMessage();
    }
    {
        ArrowSchemaWrapper schema;
        createStructSchema(&schema, 3);
        createSchema<int64_t>(schema.children[0], "from");
        createSchema<int64_t>(schema.children[1], "to");
        createSchema<int64_t>(schema.children[2], "weight");
        std::vector<int64_t> from = {0, 0, 0, 1, 1, 2};
        std::vector<int64_t> to = {1, 1, 2, 3, 3, 3};
        std::vector<int64_t> w = {1, 2, 3, 4, 5, 6};
        std::vector<ArrowArrayWrapper> batches;
        batches.push_back(
            createStructArray(6, {[&](ArrowArray* a) { createInt64Array(a, from); },
                                     [&](ArrowArray* a) { createInt64Array(a, to); },
                                     [&](ArrowArray* a) { createInt64Array(a, w); }}));
        auto r = ArrowTableSupport::createRelTableFromArrowTable(*conn, "rb_edge", "rb_node",
            "rb_node", std::move(schema), std::move(batches));
        ASSERT_TRUE(r.queryResult->isSuccess()) << r.queryResult->getErrorMessage();
    }

    const std::vector<std::string> expected{"1|4", "1|5", "2|4", "2|5", "3|6"};
    auto checkTwoHop = [&](const std::string& query) {
        // Without a hash join the extends chain, so the second reads the first one's output.
        const auto plan = conn->query("EXPLAIN LOGICAL " + query)->toString();
        EXPECT_NE(plan.find("EXTEND"), std::string::npos) << plan;
        EXPECT_EQ(plan.find("HASH_JOIN"), std::string::npos) << plan;
        auto result = conn->query(query);
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        EXPECT_EQ(
            lbug::testing::TestHelper::convertResultToString(*result, true /* checkOutputOrder */),
            expected)
            << query;
    };
    checkTwoHop("MATCH (a:rb_node {id: 0})-[r1:rb_edge]->(b:rb_node)-[r2:rb_edge]->(c:rb_node) "
                "RETURN r1.weight, r2.weight ORDER BY r1.weight, r2.weight");
    checkTwoHop("MATCH (a:rb_node)-[r1:rb_edge]->(b:rb_node)-[r2:rb_edge]->(c:rb_node {id: 3}) "
                "RETURN r1.weight, r2.weight ORDER BY r1.weight, r2.weight");
}

TEST_F(ArrowRelTableTest, LargeBatchArrowRelTable) {
    constexpr int64_t NUM_NODES = 2050;
    constexpr int64_t NUM_EDGES = 2049;
    constexpr int64_t SPLIT = 2048;

    {
        ArrowSchemaWrapper schema;
        createStructSchema(&schema, 1);
        createSchema<int64_t>(schema.children[0], "id");
        std::vector<int64_t> ids(NUM_NODES);
        std::iota(ids.begin(), ids.end(), int64_t(0));
        std::vector<ArrowArrayWrapper> batches;
        batches.push_back(
            createStructArray(NUM_NODES, {[&](ArrowArray* a) { createInt64Array(a, ids); }}));
        auto r = ArrowTableSupport::createViewFromArrowTable(*conn, "lb_person", std::move(schema),
            std::move(batches));
        ASSERT_TRUE(r.queryResult->isSuccess()) << r.queryResult->getErrorMessage();
    }

    {
        ArrowSchemaWrapper schema;
        createStructSchema(&schema, 3);
        createSchema<int64_t>(schema.children[0], "from");
        createSchema<int64_t>(schema.children[1], "to");
        createSchema<int64_t>(schema.children[2], "weight");

        std::vector<int64_t> frm0(SPLIT), to0(SPLIT), w0(SPLIT);
        for (int64_t i = 0; i < SPLIT; ++i) {
            frm0[i] = i;
            to0[i] = i + 1;
            w0[i] = i;
        }

        std::vector<ArrowArrayWrapper> batches;
        batches.push_back(
            createStructArray(SPLIT, {[&](ArrowArray* a) { createInt64Array(a, frm0); },
                                         [&](ArrowArray* a) { createInt64Array(a, to0); },
                                         [&](ArrowArray* a) { createInt64Array(a, w0); }}));
        batches.push_back(
            createStructArray(1, {[](ArrowArray* a) { createInt64Array(a, {2048}); },
                                     [](ArrowArray* a) { createInt64Array(a, {2049}); },
                                     [](ArrowArray* a) { createInt64Array(a, {2048}); }}));

        auto r = ArrowTableSupport::createRelTableFromArrowTable(*conn, "lb_chain", "lb_person",
            "lb_person", std::move(schema), std::move(batches));
        ASSERT_TRUE(r.queryResult->isSuccess()) << r.queryResult->getErrorMessage();
    }

    auto countResult = conn->query("MATCH (:lb_person)-[:lb_chain]->(:lb_person) RETURN count(*)");
    ASSERT_TRUE(countResult->isSuccess()) << countResult->getErrorMessage();
    ASSERT_EQ(countResult->getNext()->getValue(0)->getValue<int64_t>(), NUM_EDGES);

    auto sumResult =
        conn->query("MATCH (:lb_person)-[e:lb_chain]->(:lb_person) RETURN sum(e.weight)");
    ASSERT_TRUE(sumResult->isSuccess()) << sumResult->getErrorMessage();
    ASSERT_EQ(sumResult->getNext()->getValue(0)->getValue<common::int128_t>(), 2098176);
}

// The last extend of the fork's chain reads a chunk its child does not refill.
TEST_F(ArrowRelTableTest, ForkOverArrowRelTablesKeepsCrossProduct) {
    auto setup = conn->query("CREATE NODE TABLE P(id INT64 PRIMARY KEY);"
                             "CREATE NODE TABLE X(id INT64 PRIMARY KEY);"
                             "CREATE NODE TABLE Y(id INT64 PRIMARY KEY);"
                             "CREATE NODE TABLE Z(id INT64 PRIMARY KEY);"
                             "CREATE NODE TABLE W(id INT64 PRIMARY KEY);"
                             "CREATE (:P {id: 1});"
                             "UNWIND range(1, 4) AS i CREATE (:X {id: i}), (:Z {id: i});"
                             "UNWIND range(1, 6) AS i CREATE (:Y {id: i}), (:W {id: i});");
    ASSERT_TRUE(setup->isSuccess()) << setup->getErrorMessage();

    auto createRel = [&](const std::string& name, const std::string& src, const std::string& dst,
                         const std::vector<int64_t>& from, const std::vector<int64_t>& to) {
        ArrowSchemaWrapper schema;
        createStructSchema(&schema, 2);
        createSchema<int64_t>(schema.children[0], "from");
        createSchema<int64_t>(schema.children[1], "to");
        std::vector<ArrowArrayWrapper> arrays;
        arrays.push_back(createStructArray(from.size(),
            {[&](ArrowArray* array) { createInt64Array(array, from); },
                [&](ArrowArray* array) { createInt64Array(array, to); }}));
        auto result = ArrowTableSupport::createRelTableFromArrowTable(*conn, name, src, dst,
            std::move(schema), std::move(arrays));
        ASSERT_TRUE(result.queryResult->isSuccess()) << result.queryResult->getErrorMessage();
    };
    createRel("p_x", "P", "X", {1, 1, 1, 1}, {1, 2, 3, 4});
    createRel("p_y", "P", "Y", {1, 1, 1, 1, 1, 1}, {1, 2, 3, 4, 5, 6});
    createRel("x_z", "X", "Z", {1, 2, 3, 4}, {1, 2, 3, 4});
    createRel("y_w", "Y", "W", {1, 2, 3, 4, 5, 6}, {1, 2, 3, 4, 5, 6});

    auto result = conn->query("MATCH (p:P)-[:p_x]->(x:X)-[:x_z]->(z:Z), "
                              "(p)-[:p_y]->(y:Y)-[:y_w]->(w:W) WHERE p.id > 0 RETURN count(*)");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 24);
}

TEST_F(ArrowRelTableTest, CreateArrowRelTableReservedTableName) {
    // Use a reserved word as the relationship table name
    createArrowPersonTable(*conn);

    std::vector<int64_t> from = {1, 1, 2};
    std::vector<int64_t> to = {2, 3, 3};
    std::vector<int64_t> weight = {10, 20, 30};

    ArrowSchemaWrapper schema;
    createStructSchema(&schema, 3);
    createSchema<int64_t>(schema.children[0], "from");
    createSchema<int64_t>(schema.children[1], "to");
    createSchema<int64_t>(schema.children[2], "weight");

    std::vector<ArrowArrayWrapper> arrays;
    arrays.push_back(
        createStructArray(from.size(), {[&](ArrowArray* a) { createInt64Array(a, from); },
                                           [&](ArrowArray* a) { createInt64Array(a, to); },
                                           [&](ArrowArray* a) { createInt64Array(a, weight); }}));

    // "index" is a reserved word
    auto result = ArrowTableSupport::createRelTableFromArrowTable(*conn, "index",
        "arrow_rel_person", "arrow_rel_person", std::move(schema), std::move(arrays));
    ASSERT_TRUE(result.queryResult->isSuccess()) << result.queryResult->getErrorMessage();

    auto countResult =
        conn->query("MATCH (:arrow_rel_person)-[`index`]->(:arrow_rel_person) RETURN count(*)");
    ASSERT_TRUE(countResult->isSuccess()) << countResult->getErrorMessage();
    ASSERT_EQ(countResult->getNext()->getValue(0)->getValue<int64_t>(), 3);

    auto sumResult = conn->query(
        "MATCH (:arrow_rel_person)-[e:`index`]->(:arrow_rel_person) RETURN sum(e.weight)");
    ASSERT_TRUE(sumResult->isSuccess()) << sumResult->getErrorMessage();
    ASSERT_EQ(sumResult->getNext()->getValue(0)->getValue<common::int128_t>(), 60);
}

class ArrowRelTableComplexTypesTest : public lbug::testing::EmptyDBTest {
protected:
    void SetUp() override {
        EmptyDBTest::SetUp();
        createDBAndConn();
    }
};

TEST_F(ArrowRelTableComplexTypesTest, MultiBatchNodesAndRelsWithComplexTypes) {
    createComplexArrowPersonTable(*conn);
    createComplexArrowKnowsTable(*conn);

    auto result = conn->query("MATCH (a:person)-[e:knows]->(b:person) WHERE e.label = 'friend' "
                              "RETURN a.name, b.name, e.weight ORDER BY e.weight");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();

    const std::vector<std::tuple<std::string, std::string, int64_t>> expected = {
        {"Alice", "Bob", 10}, {"Carol", "Eve", 15}, {"Bob", "Carol", 30}};
    for (const auto& [src, dst, weight] : expected) {
        ASSERT_TRUE(result->hasNext());
        auto row = result->getNext();
        ASSERT_EQ(row->getValue(0)->getValue<std::string>(), src);
        ASSERT_EQ(row->getValue(1)->getValue<std::string>(), dst);
        ASSERT_EQ(row->getValue(2)->getValue<int64_t>(), weight);
    }
    ASSERT_FALSE(result->hasNext());
}

TEST_F(ArrowRelTableComplexTypesTest, RelTableFilterByDateProp) {
    createComplexArrowPersonTable(*conn);
    createComplexArrowKnowsTable(*conn);

    auto result =
        conn->query("MATCH (a:person)-[e:knows]->(b:person) WHERE e.since < date('2022-01-01') "
                    "RETURN a.name, b.name ORDER BY a.id, b.id");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();

    const std::vector<std::pair<std::string, std::string>> expected = {{"Alice", "Bob"},
        {"Alice", "Carol"}, {"Bob", "Dave"}};
    for (const auto& [src, dst] : expected) {
        ASSERT_TRUE(result->hasNext());
        auto row = result->getNext();
        ASSERT_EQ(row->getValue(0)->getValue<std::string>(), src);
        ASSERT_EQ(row->getValue(1)->getValue<std::string>(), dst);
    }
    ASSERT_FALSE(result->hasNext());
}

TEST_F(ArrowRelTableComplexTypesTest, RelTableFilterByLabelAndReturnMultipleProps) {
    createComplexArrowPersonTable(*conn);
    createComplexArrowKnowsTable(*conn);

    auto result = conn->query("MATCH (a:person)-[e:knows]->(b:person) WHERE e.label = 'mentor' "
                              "RETURN a.name, b.name, e.weight, e.label");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_TRUE(result->hasNext());
    auto row = result->getNext();
    ASSERT_EQ(row->getValue(0)->getValue<std::string>(), "Bob");
    ASSERT_EQ(row->getValue(1)->getValue<std::string>(), "Dave");
    ASSERT_EQ(row->getValue(2)->getValue<int64_t>(), 40);
    ASSERT_EQ(row->getValue(3)->getValue<std::string>(), "mentor");
    ASSERT_FALSE(result->hasNext());
}

TEST_F(ArrowRelTableComplexTypesTest, RelTableBwdScanWithComplexTypes) {
    createComplexArrowPersonTable(*conn);
    createComplexArrowKnowsTable(*conn);

    auto result = conn->query("MATCH (a:person)<-[e:knows]-(b:person) WHERE e.weight > 25 "
                              "RETURN a.name, b.name, e.weight ORDER BY e.weight");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();

    const std::vector<std::tuple<std::string, std::string, int64_t>> expected = {
        {"Carol", "Bob", 30}, {"Dave", "Bob", 40}};
    for (const auto& [dst, src, weight] : expected) {
        ASSERT_TRUE(result->hasNext());
        auto row = result->getNext();
        ASSERT_EQ(row->getValue(0)->getValue<std::string>(), dst);
        ASSERT_EQ(row->getValue(1)->getValue<std::string>(), src);
        ASSERT_EQ(row->getValue(2)->getValue<int64_t>(), weight);
    }
    ASSERT_FALSE(result->hasNext());
}

TEST_F(ArrowRelTableComplexTypesTest, RelTableNodeDateFilter) {
    createComplexArrowPersonTable(*conn);
    createComplexArrowKnowsTable(*conn);

    auto result =
        conn->query("MATCH (a:person)-[:knows]->(b:person) WHERE a.join_date < date('2022-01-01') "
                    "RETURN a.name, b.name ORDER BY a.id, b.id");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();

    const std::vector<std::pair<std::string, std::string>> expected = {{"Alice", "Bob"},
        {"Alice", "Carol"}, {"Bob", "Carol"}, {"Bob", "Dave"}};
    for (const auto& [src, dst] : expected) {
        ASSERT_TRUE(result->hasNext());
        auto row = result->getNext();
        ASSERT_EQ(row->getValue(0)->getValue<std::string>(), src);
        ASSERT_EQ(row->getValue(1)->getValue<std::string>(), dst);
    }
    ASSERT_FALSE(result->hasNext());
}

TEST_F(ArrowRelTableComplexTypesTest, RelTableSelfJoinComplexProps) {
    createComplexArrowPersonTable(*conn);
    createComplexArrowKnowsTable(*conn);
    createComplexArrowCityTable(*conn);
    createComplexArrowLivesInTable(*conn);

    auto result = conn->query(
        "MATCH (a:person)-[e:knows]->(b:person), (a)-[:livesin]->(c:city), (b)-[:livesin]->(c) "
        "RETURN a.name, b.name, c.name, e.label ORDER BY a.name, b.name");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_TRUE(result->hasNext());
    auto row = result->getNext();
    ASSERT_EQ(row->getValue(0)->getValue<std::string>(), "Alice");
    ASSERT_EQ(row->getValue(1)->getValue<std::string>(), "Bob");
    ASSERT_EQ(row->getValue(2)->getValue<std::string>(), "Waterloo");
    ASSERT_EQ(row->getValue(3)->getValue<std::string>(), "friend");
    ASSERT_FALSE(result->hasNext());
}

class ArrowRelTableLargeBatchComplexTest : public lbug::testing::EmptyDBTest {
protected:
    void SetUp() override {
        EmptyDBTest::SetUp();
        createDBAndConn();
        createLargeBatchComplexGraph(*conn);
    }
};

TEST_F(ArrowRelTableLargeBatchComplexTest, LargeBatchComplexFilter_DateProperty) {
    auto result = conn->query(
        "MATCH (:lb_person)-[e:lb_chain]->(:lb_person) WHERE e.since = date('2020-01-01') "
        "RETURN e.weight ORDER BY e.weight");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    for (int64_t expected = 0; expected < 5; ++expected) {
        ASSERT_TRUE(result->hasNext());
        ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), expected);
    }
    ASSERT_FALSE(result->hasNext());
}

TEST_F(ArrowRelTableLargeBatchComplexTest, LargeBatchComplexFilter_LabelProperty) {
    auto result =
        conn->query("MATCH (:lb_person)-[e:lb_chain]->(:lb_person) WHERE e.label = 'first3' "
                    "RETURN e.weight, e.label ORDER BY e.weight");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    for (int64_t expected = 0; expected < 3; ++expected) {
        ASSERT_TRUE(result->hasNext());
        auto row = result->getNext();
        ASSERT_EQ(row->getValue(0)->getValue<int64_t>(), expected);
        ASSERT_EQ(row->getValue(1)->getValue<std::string>(), "first3");
    }
    ASSERT_FALSE(result->hasNext());
}

class ArrowRelTableMixedTest : public lbug::testing::EmptyDBTest {
protected:
    void SetUp() override {
        EmptyDBTest::SetUp();
        createDBAndConn();
    }
};

TEST_F(ArrowRelTableMixedTest, ArrowNodesNativeRel_QueryByWeight) {
    GTEST_SKIP()
        << "Native relationships over Arrow node tables currently crash during creation/execution.";
}

TEST_F(ArrowRelTableMixedTest, ArrowNodesNativeRel_BackwardNodeFilter) {
    GTEST_SKIP()
        << "Native relationships over Arrow node tables currently crash during creation/execution.";
}

TEST_F(ArrowRelTableMixedTest, NativeNodesArrowRel_QueryByWeight) {
    createComplexNativePersonTable(*conn);
    createComplexArrowKnowsTable(*conn);

    auto result = conn->query("MATCH (a:person)-[e:knows]->(b:person) WHERE e.weight >= 20 "
                              "RETURN a.name, b.name, e.weight ORDER BY e.weight");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();

    const std::vector<std::tuple<std::string, std::string, int64_t>> expected = {
        {"Alice", "Carol", 20}, {"Bob", "Carol", 30}, {"Bob", "Dave", 40}};
    for (const auto& [src, dst, weight] : expected) {
        ASSERT_TRUE(result->hasNext());
        auto row = result->getNext();
        ASSERT_EQ(row->getValue(0)->getValue<std::string>(), src);
        ASSERT_EQ(row->getValue(1)->getValue<std::string>(), dst);
        ASSERT_EQ(row->getValue(2)->getValue<int64_t>(), weight);
    }
    ASSERT_FALSE(result->hasNext());
}

TEST_F(ArrowRelTableMixedTest, NativeNodesArrowRel_DateFilter) {
    createComplexNativePersonTable(*conn);
    createComplexArrowKnowsTable(*conn);

    auto result =
        conn->query("MATCH (a:person)-[e:knows]->(b:person) WHERE e.since < date('2022-01-01') "
                    "RETURN a.name, b.name ORDER BY a.id, b.id");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();

    const std::vector<std::pair<std::string, std::string>> expected = {{"Alice", "Bob"},
        {"Alice", "Carol"}, {"Bob", "Dave"}};
    for (const auto& [src, dst] : expected) {
        ASSERT_TRUE(result->hasNext());
        auto row = result->getNext();
        ASSERT_EQ(row->getValue(0)->getValue<std::string>(), src);
        ASSERT_EQ(row->getValue(1)->getValue<std::string>(), dst);
    }
    ASSERT_FALSE(result->hasNext());
}

TEST_F(ArrowRelTableMixedTest, AllStorageTypes_TwoHopCity) {
    GTEST_SKIP()
        << "Native relationships over Arrow node tables currently crash during creation/execution.";
}

TEST_F(ArrowRelTableMixedTest, AllStorageTypes_BackwardTwoHopCity) {
    GTEST_SKIP()
        << "Native relationships over Arrow node tables currently crash during creation/execution.";
}

class ArrowRelTableImmutabilityTest : public lbug::testing::EmptyDBTest {
protected:
    void SetUp() override {
        EmptyDBTest::SetUp();
        createDBAndConn();
        createComplexArrowPersonTable(*conn);
        createComplexArrowKnowsTable(*conn);
    }
};

TEST_F(ArrowRelTableImmutabilityTest, NodeTableAlterFails) {
    GTEST_SKIP() << "This branch currently allows ALTER TABLE on Arrow node tables.";
    auto result = conn->query("ALTER TABLE person RENAME TO person2");
    ASSERT_FALSE(result->isSuccess());
    ASSERT_TRUE(result->getErrorMessage().find("immutable") != std::string::npos);
}

TEST_F(ArrowRelTableImmutabilityTest, NodeTableInsertFails) {
    auto result = conn->query(
        "CREATE (:person {id: 99, name: 'X', age: 1, join_date: date('2020-01-01'), scores: [1]})");
    ASSERT_FALSE(result->isSuccess());
    ASSERT_TRUE(result->getErrorMessage().find("Cannot insert") != std::string::npos);
}

TEST_F(ArrowRelTableImmutabilityTest, NodeTableUpdateFails) {
    GTEST_SKIP()
        << "Arrow node UPDATE currently crashes instead of returning an immutability error.";
}

TEST_F(ArrowRelTableImmutabilityTest, NodeTableDeleteFails) {
    GTEST_SKIP()
        << "Arrow node DELETE currently crashes instead of returning an immutability error.";
}

TEST_F(ArrowRelTableImmutabilityTest, RelTableAlterFails) {
    GTEST_SKIP() << "This branch currently allows ALTER TABLE on Arrow relationship tables.";
    auto result = conn->query("ALTER TABLE knows RENAME TO knows2");
    ASSERT_FALSE(result->isSuccess());
    ASSERT_TRUE(result->getErrorMessage().find("immutable") != std::string::npos);
}

TEST_F(ArrowRelTableImmutabilityTest, RelTableInsertFails) {
    auto result = conn->query(
        "MATCH (a:person), (b:person) WHERE a.name = 'Alice' AND b.name = 'Bob' "
        "CREATE (a)-[:knows {weight: 99, label: 'x', since: date('2020-01-01'), hops: [1]}]->(b)");
    ASSERT_FALSE(result->isSuccess());
    ASSERT_TRUE(result->getErrorMessage().find("Cannot insert") != std::string::npos);
}

TEST_F(ArrowRelTableImmutabilityTest, RelTableUpdateFails) {
    auto result =
        conn->query("MATCH (:person)-[e:knows]->(:person) WHERE e.weight = 10 SET e.weight = 11");
    ASSERT_FALSE(result->isSuccess());
    ASSERT_TRUE(result->getErrorMessage().find("Cannot update") != std::string::npos);
}

TEST_F(ArrowRelTableImmutabilityTest, RelTableDeleteFails) {
    auto result = conn->query("MATCH (:person)-[e:knows]->(:person) WHERE e.weight = 10 DELETE e");
    ASSERT_FALSE(result->isSuccess());
    ASSERT_TRUE(result->getErrorMessage().find("Cannot delete") != std::string::npos);
}

// Regression test for #1527: primary key match over Arrow rel table must not return node 0's rels.
TEST_F(ArrowRelTableTest, MatchPrimaryKeyOverArrowRelTableDoesNotReturnFirstNodeRels) {
    createNativePersonTable(*conn);
    createArrowKnowsTable(*conn);

    auto result =
        conn->query("MATCH (a:arrow_rel_person {id: 2})-[e:arrow_rel_knows]->(b:arrow_rel_person) "
                    "RETURN b.id, e.weight");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_TRUE(result->hasNext());
    auto row = result->getNext();
    ASSERT_EQ(row->getValue(0)->getValue<int64_t>(), 3);
    ASSERT_EQ(row->getValue(1)->getValue<int64_t>(), 30);
    ASSERT_FALSE(result->hasNext());

    auto resultEmpty =
        conn->query("MATCH (a:arrow_rel_person {id: 3})-[e:arrow_rel_knows]->(b:arrow_rel_person) "
                    "RETURN b.id, e.weight");
    ASSERT_TRUE(resultEmpty->isSuccess()) << resultEmpty->getErrorMessage();
    ASSERT_FALSE(resultEmpty->hasNext());
}
