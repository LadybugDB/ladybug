#include <cstring>
#include <memory>
#include <vector>

#include "api_test/api_test.h"
#include "arrow_test_utils.h"
#include "common/arrow/arrow.h"
#include "gtest/gtest.h"
#include "storage/table/arrow_node_table.h"
#include "storage/table/arrow_table_support.h"

using namespace lbug;
using namespace lbug::storage;

class ArrowNodeTableTest : public lbug::testing::ApiTest {
protected:
};

TEST_F(ArrowNodeTableTest, CreateArrowTableFromVectors) {
    // Create test data
    std::vector<int32_t> intData = {1, 2, 3, 4, 5};
    std::vector<std::string> stringData = {"a", "b", "c", "d", "e"};

    // Create Arrow schema with 2 fields
    ArrowSchema schema;
    createStructSchema(&schema, 2);
    createSchema<int32_t>(schema.children[0], "int_col");
    createSchema<std::string>(schema.children[1], "string_col");

    // Create Arrow array with 2 children
    ArrowArray array;
    array.length = intData.size();
    array.null_count = 0;
    array.offset = 0;
    array.n_buffers = 1;
    array.n_children = 2;
    array.buffers = static_cast<const void**>(malloc(sizeof(void*)));
    array.buffers[0] = nullptr;
    array.children = static_cast<ArrowArray**>(malloc(sizeof(ArrowArray*) * 2));
    for (int i = 0; i < 2; i++) {
        array.children[i] = static_cast<ArrowArray*>(malloc(sizeof(ArrowArray)));
    }
    createInt32Array(array.children[0], intData);
    createStringArray(array.children[1], stringData);
    array.dictionary = nullptr;
    array.release = [](ArrowArray* arr) {
        if (arr->children) {
            for (int64_t i = 0; i < arr->n_children; i++) {
                if (arr->children[i]->release) {
                    arr->children[i]->release(arr->children[i]);
                }
                free(arr->children[i]);
            }
            free(arr->children);
        }
        if (arr->buffers) {
            free(const_cast<void**>(arr->buffers));
        }
        arr->release = nullptr;
    };
    array.private_data = nullptr;

    // Verify properties
    EXPECT_EQ(array.length, 5);
    EXPECT_EQ(array.n_children, 2);
    EXPECT_STREQ(schema.children[0]->name, "int_col");
    EXPECT_STREQ(schema.children[1]->name, "string_col");

    // Cleanup
    if (schema.release)
        schema.release(&schema);
    if (array.release)
        array.release(&array);
}

TEST_F(ArrowNodeTableTest, ArrowTableTypeConversions) {
    // Test various data types
    std::vector<int64_t> int64Data = {1000000000LL, 2000000000LL, 3000000000LL};
    std::vector<double> doubleData = {1.1, 2.2, 3.3};
    std::vector<bool> boolData = {true, false, true};

    // Create Arrow schema with 3 fields
    ArrowSchema schema;
    createStructSchema(&schema, 3);
    createSchema<int64_t>(schema.children[0], "int64_col");
    createSchema<double>(schema.children[1], "double_col");
    createSchema<bool>(schema.children[2], "bool_col");

    // Create Arrow array with 3 children
    ArrowArray array;
    array.length = int64Data.size();
    array.null_count = 0;
    array.offset = 0;
    array.n_buffers = 1;
    array.n_children = 3;
    array.buffers = static_cast<const void**>(malloc(sizeof(void*)));
    array.buffers[0] = nullptr;
    array.children = static_cast<ArrowArray**>(malloc(sizeof(ArrowArray*) * 3));
    for (int i = 0; i < 3; i++) {
        array.children[i] = static_cast<ArrowArray*>(malloc(sizeof(ArrowArray)));
    }
    createInt64Array(array.children[0], int64Data);
    createDoubleArray(array.children[1], doubleData);
    createBoolArray(array.children[2], boolData);
    array.dictionary = nullptr;
    array.release = [](ArrowArray* arr) {
        if (arr->children) {
            for (int64_t i = 0; i < arr->n_children; i++) {
                if (arr->children[i]->release) {
                    arr->children[i]->release(arr->children[i]);
                }
                free(arr->children[i]);
            }
            free(arr->children);
        }
        if (arr->buffers) {
            free(const_cast<void**>(arr->buffers));
        }
        arr->release = nullptr;
    };
    array.private_data = nullptr;

    // Verify properties
    EXPECT_EQ(array.length, 3);
    EXPECT_EQ(array.n_children, 3);

    // Verify format strings (types)
    EXPECT_STREQ(schema.children[0]->format, "l"); // int64
    EXPECT_STREQ(schema.children[1]->format, "g"); // double
    EXPECT_STREQ(schema.children[2]->format, "b"); // bool

    // Cleanup
    if (schema.release)
        schema.release(&schema);
    if (array.release)
        array.release(&array);
}

TEST_F(ArrowNodeTableTest, EmptyArrowTable) {
    // Create empty data
    std::vector<int32_t> emptyData;

    // Create Arrow schema
    ArrowSchema schema;
    createStructSchema(&schema, 1);
    createSchema<int32_t>(schema.children[0], "col");

    // Create Arrow array
    ArrowArray array;
    array.length = 0;
    array.null_count = 0;
    array.offset = 0;
    array.n_buffers = 1;
    array.n_children = 1;
    array.buffers = static_cast<const void**>(malloc(sizeof(void*)));
    array.buffers[0] = nullptr;
    array.children = static_cast<ArrowArray**>(malloc(sizeof(ArrowArray*)));
    array.children[0] = static_cast<ArrowArray*>(malloc(sizeof(ArrowArray)));
    createInt32Array(array.children[0], emptyData);
    array.dictionary = nullptr;
    array.release = [](ArrowArray* arr) {
        if (arr->children) {
            for (int64_t i = 0; i < arr->n_children; i++) {
                if (arr->children[i]->release) {
                    arr->children[i]->release(arr->children[i]);
                }
                free(arr->children[i]);
            }
            free(arr->children);
        }
        if (arr->buffers) {
            free(const_cast<void**>(arr->buffers));
        }
        arr->release = nullptr;
    };
    array.private_data = nullptr;

    // Verify empty table properties
    EXPECT_EQ(array.length, 0);
    EXPECT_EQ(array.n_children, 1);
    EXPECT_EQ(array.children[0]->length, 0);

    // Cleanup
    if (schema.release)
        schema.release(&schema);
    if (array.release)
        array.release(&array);
}

TEST_F(ArrowNodeTableTest, ArrowTableLargeData) {
    // Test with larger dataset
    const size_t largeSize = 10000;
    std::vector<int32_t> largeData(largeSize);
    for (size_t i = 0; i < largeSize; i++) {
        largeData[i] = static_cast<int32_t>(i);
    }

    // Create Arrow schema
    ArrowSchema schema;
    createStructSchema(&schema, 1);
    createSchema<int32_t>(schema.children[0], "col");

    // Create Arrow array
    ArrowArray array;
    array.length = largeSize;
    array.null_count = 0;
    array.offset = 0;
    array.n_buffers = 1;
    array.n_children = 1;
    array.buffers = static_cast<const void**>(malloc(sizeof(void*)));
    array.buffers[0] = nullptr;
    array.children = static_cast<ArrowArray**>(malloc(sizeof(ArrowArray*)));
    array.children[0] = static_cast<ArrowArray*>(malloc(sizeof(ArrowArray)));
    createInt32Array(array.children[0], largeData);
    array.dictionary = nullptr;
    array.release = [](ArrowArray* arr) {
        if (arr->children) {
            for (int64_t i = 0; i < arr->n_children; i++) {
                if (arr->children[i]->release) {
                    arr->children[i]->release(arr->children[i]);
                }
                free(arr->children[i]);
            }
            free(arr->children);
        }
        if (arr->buffers) {
            free(const_cast<void**>(arr->buffers));
        }
        arr->release = nullptr;
    };
    array.private_data = nullptr;

    // Verify table properties
    EXPECT_EQ(array.length, largeSize);
    EXPECT_EQ(array.n_children, 1);

    // Verify data integrity (spot check)
    auto* data = static_cast<const int32_t*>(array.children[0]->buffers[1]);
    EXPECT_EQ(data[0], 0);
    EXPECT_EQ(data[100], 100);
    EXPECT_EQ(data[largeSize - 1], static_cast<int32_t>(largeSize - 1));

    // Cleanup
    if (schema.release)
        schema.release(&schema);
    if (array.release)
        array.release(&array);
}

TEST_F(ArrowNodeTableTest, CreateArrowTableReservedFieldNames) {
    // Use reserved word "index" as a field name
    std::vector<int32_t> indexData = {10, 20};
    std::vector<std::string> valueData = {"foo", "bar"};

    ArrowSchemaWrapper schema;
    createStructSchema(&schema, 2);
    createSchema<int32_t>(schema.children[0], "index");
    createSchema<std::string>(schema.children[1], "value");

    std::vector<ArrowArrayWrapper> arrays;
    arrays.push_back(createStructArray(indexData.size(),
        {[&](ArrowArray* a) { createInt32Array(a, indexData); },
            [&](ArrowArray* a) { createStringArray(a, valueData); }}));

    auto result = ArrowTableSupport::createViewFromArrowTable(*conn, "t1", std::move(schema),
        std::move(arrays));
    ASSERT_TRUE(result.queryResult->isSuccess()) << result.queryResult->getErrorMessage();

    // Query back to confirm data was ingested
    auto queryResult = conn->query("MATCH (n:t1) RETURN n.`index`, n.value ORDER BY n.`index`");
    ASSERT_TRUE(queryResult->isSuccess()) << queryResult->getErrorMessage();
    ASSERT_TRUE(queryResult->hasNext());
    auto row = queryResult->getNext();
    ASSERT_EQ(row->getValue(0)->getValue<int32_t>(), 10);
    ASSERT_EQ(row->getValue(1)->getValue<std::string>(), "foo");
    ASSERT_TRUE(queryResult->hasNext());
    row = queryResult->getNext();
    ASSERT_EQ(row->getValue(0)->getValue<int32_t>(), 20);
    ASSERT_EQ(row->getValue(1)->getValue<std::string>(), "bar");
}

TEST_F(ArrowNodeTableTest, CreateArrowTableIrregularFieldNames) {
    // Use field names with a space and a leading digit
    std::vector<int32_t> col1Data = {1, 2};
    std::vector<std::string> col2Data = {"x", "y"};

    ArrowSchemaWrapper schema;
    createStructSchema(&schema, 2);
    createSchema<int32_t>(schema.children[0], "my column");
    createSchema<std::string>(schema.children[1], "2nd");

    std::vector<ArrowArrayWrapper> arrays;
    arrays.push_back(createStructArray(col1Data.size(),
        {[&](ArrowArray* a) { createInt32Array(a, col1Data); },
            [&](ArrowArray* a) { createStringArray(a, col2Data); }}));

    auto result = ArrowTableSupport::createViewFromArrowTable(*conn, "t2", std::move(schema),
        std::move(arrays));
    ASSERT_TRUE(result.queryResult->isSuccess()) << result.queryResult->getErrorMessage();

    // Query back to confirm data was ingested
    auto queryResult =
        conn->query("MATCH (n:t2) RETURN n.`my column`, n.`2nd` ORDER BY n.`my column`");
    ASSERT_TRUE(queryResult->isSuccess()) << queryResult->getErrorMessage();
    ASSERT_TRUE(queryResult->hasNext());
    auto row = queryResult->getNext();
    ASSERT_EQ(row->getValue(0)->getValue<int32_t>(), 1);
    ASSERT_EQ(row->getValue(1)->getValue<std::string>(), "x");
    ASSERT_TRUE(queryResult->hasNext());
    row = queryResult->getNext();
    ASSERT_EQ(row->getValue(0)->getValue<int32_t>(), 2);
    ASSERT_EQ(row->getValue(1)->getValue<std::string>(), "y");
}

TEST_F(ArrowNodeTableTest, FieldOfNullStructIsNull) {
    std::vector<int64_t> ids = {1, 2};
    std::vector<int64_t> fieldValues = {10, 20};

    ArrowSchemaWrapper schema;
    createStructSchema(&schema, 2);
    createSchema<int64_t>(schema.children[0], "id");
    createStructSchema(schema.children[1], 1);
    schema.children[1]->name = "s";
    createSchema<int64_t>(schema.children[1]->children[0], "a");

    // The second struct is null while its child slot still holds 20, which Arrow allows.
    static const uint8_t onlyFirstValid = 0b01;
    std::vector<ArrowArrayWrapper> arrays;
    arrays.push_back(createStructArray(ids.size(),
        {[&](ArrowArray* a) { createInt64Array(a, ids); },
            [&](ArrowArray* a) {
                auto structArray = createStructArray(fieldValues.size(),
                    {[&](ArrowArray* f) { createInt64Array(f, fieldValues); }});
                *a = structArray;
                structArray.release = nullptr;
                a->buffers[0] = &onlyFirstValid;
                a->null_count = 1;
            }}));

    auto result = ArrowTableSupport::createViewFromArrowTable(*conn, "t3", std::move(schema),
        std::move(arrays));
    ASSERT_TRUE(result.queryResult->isSuccess()) << result.queryResult->getErrorMessage();

    auto queryResult = conn->query("MATCH (n:t3) RETURN n.id, n.s IS NULL, n.s.a ORDER BY n.id");
    ASSERT_TRUE(queryResult->isSuccess()) << queryResult->getErrorMessage();
    ASSERT_TRUE(queryResult->hasNext());
    auto row = queryResult->getNext();
    ASSERT_EQ(row->getValue(0)->getValue<int64_t>(), 1);
    ASSERT_FALSE(row->getValue(1)->getValue<bool>());
    ASSERT_EQ(row->getValue(2)->getValue<int64_t>(), 10);
    ASSERT_TRUE(queryResult->hasNext());
    row = queryResult->getNext();
    ASSERT_EQ(row->getValue(0)->getValue<int64_t>(), 2);
    ASSERT_TRUE(row->getValue(1)->getValue<bool>());
    ASSERT_TRUE(row->getValue(2)->isNull());
}

// The properties of an unwound node of an Arrow-backed table come from the list element or, once
// the query has written, from a join with a scan of the table.
TEST_F(ArrowNodeTableTest, PropertiesOfUnwoundNodes) {
    std::vector<int32_t> ids = {1, 2, 3};
    std::vector<int32_t> flags = {1, 0, 1};
    ArrowSchemaWrapper schema;
    createStructSchema(&schema, 2);
    createSchema<int32_t>(schema.children[0], "id");
    createSchema<int32_t>(schema.children[1], "flag");
    std::vector<ArrowArrayWrapper> arrays;
    arrays.push_back(
        createStructArray(ids.size(), {[&](ArrowArray* a) { createInt32Array(a, ids); },
                                          [&](ArrowArray* a) { createInt32Array(a, flags); }}));
    auto result = ArrowTableSupport::createViewFromArrowTable(*conn, "t4", std::move(schema),
        std::move(arrays));
    ASSERT_TRUE(result.queryResult->isSuccess()) << result.queryResult->getErrorMessage();

    auto rows = [&](const std::string& clauses) {
        auto queryResult =
            conn->query("MATCH (x:t4) WITH collect(x) AS xs UNWIND xs AS a " + clauses);
        if (!queryResult->isSuccess()) {
            return queryResult->getErrorMessage();
        }
        std::string out;
        while (queryResult->hasNext()) {
            out += queryResult->getNext()->toString();
        }
        return out;
    };
    EXPECT_EQ(rows("MATCH p = (a) RETURN a.id, properties(nodes(p), 'flag') ORDER BY a.id"),
        "1|[1]\n2|[0]\n3|[1]\n");
    EXPECT_EQ(rows("MATCH (a {flag: 1}) RETURN a.id ORDER BY a.id"), "1\n3\n");
    EXPECT_EQ(rows("OPTIONAL MATCH p = (a) WHERE a.flag = 1 RETURN a.id, p IS NULL ORDER BY a.id"),
        "1|False\n2|True\n3|False\n");
    EXPECT_EQ(rows("RETURN a.id, EXISTS { MATCH (a {flag: 1}) } ORDER BY a.id"),
        "1|True\n2|False\n3|True\n");
    ASSERT_TRUE(conn->query("CREATE NODE TABLE N(id INT64 PRIMARY KEY)")->isSuccess());
    EXPECT_EQ(rows("CREATE (:N {id: a.id}) WITH a MATCH p = (a {flag: 1}) "
                   "RETURN a.id, properties(nodes(p), 'flag') ORDER BY a.id"),
        "1|[1]\n3|[1]\n");
}
